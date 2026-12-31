# DML session runtime — current-main reconciliation

## Scope

This is a userspace DML milestone ported selectively from the historical session-orchestration work onto current main. It keeps the manager, catalog, session coordinator, tests and documentation outside kernel-core. It does not replace any kernel process, display, input or service implementation.

## Included

- Bounded desktop manifest registry with path/ID/feature validation.
- Deterministic dependency-first resolution with cycle/missing-dependency rejection and all-or-nothing output.
- Per-profile lifecycle transitions: STOPPED, STARTING, RUNNING, STOPPING and FAILED.
- A single-root session orchestrator with reverse-order shutdown, launch rollback, retained handles when stop fails, and retryable cleanup.
- Runtime-local, generation-bound session references with cross-runtime/stale-token rejection.
- An atomic nonblocking gate around public runtime operations; concurrent calls and callback re-entry fail closed with ESTATE.
- An immutable target catalog, ordered with Xfce first, KDE Plasma second, and a Windows-compatible shell research profile third. Every profile remains PLANNED.
- Host tests for registry, dependency ordering, session rollback/retry, malformed runtime state, callback re-entry, concurrency and stale session references.
- A userspace US-QWERTY Set-1 translator with shift/caps/control/alt state and malformed-event rejection, host-tested against the current input ABI. It remains a library; no kernel-backed userspace seat/event transport currently calls it.\n- A hardened window-manager/software-compositor core with client ownership, window/surface budgets, focus/grab routing, clipping, z-order, and client teardown.\n- A userspace service adapter that validates size-tagged window/input messages, accepts only transport-authenticated client IDs, routes input via a synchronous delivery callback, composes a full XRGB8888 frame, and submits it through a synchronous display-provider callback.\n- A host integration fixture that uses the existing DML runtime to start the display-service dependency before a desktop session and stop it in reverse order. This verifies the contracts compose; it is not a process-launch backend.

## Hard boundary: no production launcher

The runtime's start/stop callbacks are an abstraction exercised by mock host tests. No mock is wired into boot.

At current main, include/abi/syscall.h publishes only syscall IDs 1–8. There is no public userspace process-spawn/wait/terminate ABI or process ABI header. The kernel's internal signed native /init startup path is not a public application/session launcher. Consequently this milestone cannot yet start or stop Xorg/Wayland, Xfce or KDE.

A production adapter remains blocked on a reviewed public process ABI with:
- bounded path/argv/envp copy-in and caller-root ownership;
- execute capability and digest/signature trust admission;
- stable process identity/handle publication;
- graceful stop, authorized termination, wait/reap and timeout/cancellation;
- failure cleanup and CPL3 end-to-end tests.

Do not reuse a mock backend as a real OS adapter and do not add placeholder syscalls to imply support.

## Existing desktop-stack integration status

- Shared Desktop ABI and boot-framebuffer/device foundations are already on current main.
- Kernel-side PS/2 keyboard input foundations and USB HID decoder work exist, but there is no completed userspace seat/input service delivering keyboard and pointer events into a real session.
- The current framebuffer path binds a boot display backend. The new window-manager adapter supplies a testable presentation callback boundary, but no production display provider maps/presents the kernel framebuffer, no IPC transport or userspace seat is wired to it, and no supported Xorg/X11 or Wayland integration is complete.
- The kernel service-manager is an internal single-owner registry with selftests; a normal userspace init/service-supervision path for the desktop is not established.
- No boot-to-Xfce/KDE login, terminal launch, logout, session restart or GUI QEMU acceptance is claimed.

## Target order

1. Stabilize the public process/IPC and display/input service contracts.
2. Implement the userspace init/service bootstrap and least-privilege display/input services.
3. Connect this DML runtime to the real, reviewed process API.
4. Evaluate the compatible Xorg/X11 or Wayland route and bring up Xfce first.
5. Add KDE Plasma only after Xfce/session prerequisites; keep Windows-compatible shell as a separate later compatibility target.

## Verification

The desktop-tests workflow gate compiles and runs the DML manager/runtime/catalog/keymap suites, shared Desktop ABI tests, hardened window-manager core, and the window-manager service + DML lifecycle integration fixture with warnings as errors. The new service fixture also runs with AddressSanitizer/UndefinedBehaviorSanitizer and GCC static analysis. This is host/source verification only: it does not compile the kernel, boot QEMU, map/present the native framebuffer, deliver physical keyboard/mouse input to a userspace session, launch a real service process, or prove a supported desktop environment.


## Window-manager service adapter — 2026-12-31

The ZIP-sourced window-manager core is retained and hardened under `user/desktop/window_manager.c`. `window_manager_service.c` now connects its core operations to explicit service callbacks:
- authenticated transport peer identity for client ownership;
- bounded/size-validated window requests and trusted input events;
- synchronous input delivery to the owning client;
- bounded XRGB8888 frame composition and synchronous display presentation;
- deterministic client teardown and bounded shutdown failure handling.

The service object is single-owner-thread state. It does not read device registers, map framebuffer memory, accept raw user pointers, implement IPC transport, or own a kernel process. The service callbacks must be supplied by a future process/IPC/device adapter; they are not wired to boot.

The test suite composes the current DML runtime with this service adapter. It verifies dependency-first service startup and reverse-order shutdown, in addition to event routing and frame submission. The DML start/stop callbacks in that host fixture are test adapters, not production process launchers.


## Kernel input event bridge — 2026-12-31

`window_manager_input_bridge.c` now joins the current kernel `pros_input_event` ABI, the previously ported `pros_keymap_translate()` library, and `pros_wm_service_route_input()`. The bridge accepts only copied events from the privileged input-read boundary; it does not call the syscall itself. It bounds input batches, rejects malformed scan codes/flags, tracks translated key-down codes so key release carries the same ASCII value, marks non-text keys with an explicit raw-Set-1 code bit, and converts kernel pointer button-level state changes into desktop pointer press/release edges. Relative deltas are applied only once when a batch record changes several buttons. Callback delivery failures are counted and the failed raw record is reported as consumed because the manager may already have advanced pointer/focus/grab state; retrying a relative event would double-apply its delta.

This bridge is now part of both the Linux/GCC host integration test and the OfficeWindows desktop host suite. It still requires a real userspace seat to invoke it with events copied from the permission-checked kernel syscall; it is not yet a boot-started service.
