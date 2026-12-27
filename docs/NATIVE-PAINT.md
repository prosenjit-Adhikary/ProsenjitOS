# Native Paint — drawing, UI model, and integration status

ProsenjitOS Paint is an original, native-first raster drawing application project. It does not reuse Microsoft Paint code, assets, or branding. The repository contains a host-testable drawing core, pointer/tool controller, software-rendered UI model, and standalone application lifecycle wrapper. It is not yet a bootable native GUI application: OS process launch, a userspace display service, and a complete userspace input delivery path must be integrated before that claim is valid.

## Implemented

- Bounded 1–4096 pixel canvas dimensions (up to 16,777,216 pixels).
- ARGB pixel buffer; pencil/brush strokes via thick Bresenham lines.
- Outline/filled rectangles and ellipses; flood fill.
- Bounded undo/redo history (8 full-canvas snapshots).
- Uncompressed 24-bit BMP export and 24/32-bit BMP import with format and dimension checks.
- A controller for pencil/line, rectangle, ellipse, fill, color, brush width, pointer down/up, undo, and redo.
- A host-testable software UI model with a top tool strip, color palette, brush-width controls, canvas scaling/rendering, pointer-to-canvas coordinate mapping, and keyboard shortcuts (B/L/R/E/F, Ctrl+Z, Ctrl+Y, +/-).
- An adapter-driven application event loop (`pros_paint_app_run`) that acquires/presents a caller-owned surface, routes pointer and keyboard events, supports Ctrl+O/Ctrl+S BMP path selection, and performs deterministic cleanup on quit or callback failure.
- A versioned platform callback contract with explicit blocking event, path-selection cancellation, and callback error semantics. The OS-specific adapter remains intentionally unimplemented until the real userspace APIs exist.
- A standalone app shell owns canvas/controller/UI lifecycle, renders into a caller-owned surface, routes pointer/keyboard events, and exposes BMP open/save operations. It does not own the surface or assume a host window system.
- `paint.app.json` records application identity, version, architecture, required future capabilities, and the explicit not-yet-launchable state.
- `paint_platform.h` defines a versioned adapter contract for surface acquisition/presentation, event delivery, and file selection. It intentionally has no fake OS implementation.
- UI and app code remain in `user/apps/paint/`; no Paint code is placed in kernel-core and no direct hardware access is performed.

## Build and test

- `make paint-unit-test` runs drawing-core/controller, UI rendering/input-routing, and standalone app lifecycle/BMP round-trip regression suites.
- All suites compile with strict C11 warnings-as-errors.
- The UI test uses a caller-owned XRGB8888 surface and does not require QEMU or kernel boot.
- This target is separate from `make iso`; it does not prove that the OS can launch or display Paint.

## Remaining native integration gates

1. Complete and verify the native process spawn/exec path and a user-mode app entry point. Existing historical spawn PRs must be reconciled against current main before reuse; do not merge stale-base branches blindly.
2. Provide a versioned userspace display service/API that safely acquires a surface, reports dimensions/stride/format, and presents updates. The kernel display backend and ABI header alone are not a userspace presentation service.
3. Provide a complete userspace input event delivery path for keyboard and pointer events, with capability/permission checks and lifecycle handling. The kernel input queue/ABI alone does not route events to a Paint process.
4. Implement a real ProsenjitOS platform adapter for the versioned contract in `paint_platform.h`, including resize/device-loss handling and bounded event processing. The contract is not an implementation of those OS services.
5. Add permission-brokered VFS open/save dialogs and atomic file replacement. The current BMP core uses host `FILE *` APIs and is not yet wired to the OS VFS.
6. Add selection/crop, clipboard, text/font rendering, color picker, zoom/pan, and reviewed PNG/JPEG codec support.
7. Add an end-to-end QEMU GUI test for launch, display, keyboard/pointer interaction, save/load, close, and resource cleanup, plus native BIOS boot regression.

## Dependency and branch discipline

- The drawing/UI model is independent of the kernel and can be developed/tested on the host.
- Native process launch, display service, and input service are upstream dependencies for a bootable GUI; implement each on a current-main base and reconcile overlapping PRs before adding Paint-specific adapters.
- Current open input work and older process-spawn PR chains are not automatically merge-ready merely because they exist. Check exact base/head ancestry, source overlap, CI on the integrated candidate, and lifecycle/security gates.
- Never claim a working desktop GUI from a host test, a header, a symbol, or a successful kernel boot alone.

## Status

**Implemented and host-testable:** raster core, controller, software UI model, app lifecycle wrapper, and BMP open/save round-trip.

**Not yet runtime-verified in ProsenjitOS:** OS process entry/launch, native display presentation, userspace keyboard/pointer delivery, native VFS dialogs/atomic save, PNG support, and complete GUI session lifecycle.
