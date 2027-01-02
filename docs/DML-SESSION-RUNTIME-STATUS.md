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
- A userspace US-QWERTY Set-1 translator with shift/caps/control/alt state and malformed-event rejection, host-tested against the current input ABI. It is a library only; no userspace seat/input event loop currently calls it.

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
- The current framebuffer path binds a boot display backend; a userspace display server / presentation service and a supported Xorg/X11 or Wayland integration are not complete.
- The kernel service-manager is an internal single-owner registry with selftests; a normal userspace init/service-supervision path for the desktop is not established.
- No boot-to-Xfce/KDE login, terminal launch, logout, session restart or GUI QEMU acceptance is claimed.

## Target order

1. Stabilize the public process/IPC and display/input service contracts.
2. Implement the userspace init/service bootstrap and least-privilege display/input services.
3. Connect this DML runtime to the real, reviewed process API.
4. Evaluate the compatible Xorg/X11 or Wayland route and bring up Xfce first.
5. Add KDE Plasma only after Xfce/session prerequisites; keep Windows-compatible shell as a separate later compatibility target.

## Verification

The desktop-tests workflow gate compiles and runs the manager, DML runtime and catalog tests with warnings as errors. This verifies userspace orchestration logic only. It does not compile the kernel, boot QEMU, render a frame on the native display, deliver physical input to a userspace session, or prove a supported desktop environment.
