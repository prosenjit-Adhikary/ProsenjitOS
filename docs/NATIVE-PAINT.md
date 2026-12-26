# Native Paint — implementation foundation

ProsenjitOS Paint is an original, native-first raster drawing application project. It does not reuse Microsoft Paint code, assets, or branding. This milestone supplies a dependency-free C drawing core and a host-testable pointer/tool controller. The OS user-mode launch, userspace display-server, and input-service path remains incomplete. The current graphics work adds a boot-provided kernel framebuffer backend, not a complete desktop session.

## Implemented core
- Bounded 1–4096 pixel canvas dimensions (up to 16,777,216 pixels).
- ARGB pixel buffer; pencil/brush strokes via thick Bresenham lines.
- Outline/filled rectangles and ellipses; flood fill.
- Bounded undo/redo history (8 full-canvas snapshots).
- Uncompressed 24-bit BMP export and 24/32-bit BMP import with format and dimension checks.
- Host regression tests compiled with strict C11 warnings-as-errors.
- A separate controller for pencil/line, rectangle, ellipse, fill, color, brush width, pointer down/up, undo, and redo; it remains independent of kernel code.
- The GRUB Boot Protocol v1 path can hand off supported 32-bit RGBX/BGRX framebuffer metadata; the kernel can map that aperture as uncached MMIO and bind it through the native display-driver contract.
- The kernel framebuffer backend accepts tightly packed XRGB8888 source pixels, respects the hardware row pitch, and converts RGB/BGR byte order; unsupported boot modes leave the text console active.

## Build and test
- The Paint regression test runs as part of the existing native Linux build job through `make paint-unit-test` and `scripts/test_paint_core.sh`, using the same warnings-as-errors C11 configuration. The optional PowerShell wrapper remains available for Windows-hosted local testing; the native OS build does not depend on a separate Windows runner.
- `make paint-unit-test` tests the drawing core and frontend controller. It is separate from `make iso` and does not add GUI code to the kernel build.
- `make framebuffer-unit-test` exercises bounded XRGB8888-to-RGBX/BGRX conversion, padded destination rows, native display-driver probe/bind, info/present validation, MMIO-map failure rollback, and unmap lifecycle.
- The OS ISO/QEMU build remains on the Linux `office` runner; Paint-specific compilation and regression execution must not be moved to that runner.

## Required integration stages
1. Add a user-mode app entry point after the real userspace spawn/exec ABI is implemented.
2. Add a permission-checked userspace display-surface/present service over the kernel display backend, including bounded surface ownership and lifecycle.
3. Route keyboard and pointer events through the userspace input service and bind them to the tested frontend controller.
4. Add file-picker/save-dialog integration through the permission-brokered VFS API.
4. Add selection/crop, clipboard, text/font rendering, color picker/palette, zoom, and PNG/JPEG codecs through a reviewed userspace library strategy.
5. Run host unit tests, warnings-as-errors OS build, QEMU GUI/input tests, file round-trip tests, and native BIOS boot tests.

## Boundary and status
This milestone is a drawing-core and controller foundation, not a claim that a clickable GUI is already bootable inside ProsenjitOS. The repository does not yet have the complete userspace process-launch/display/input path needed to run it as a native GUI app. Paint remains outside `kernel/` and introduces no direct hardware access. Never load untrusted BMP data into privileged kernel code.
