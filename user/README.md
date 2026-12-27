# ProsenjitOS User Mode

User-mode programs and services are outside the kernel image.

## Desktop path

ELF loader -> process creation -> init/service manager -> display/input service boundary -> existing Xorg/X11 or Wayland -> XFCE session -> desktop applications.

The versioned display/input contracts live in `include/abi/display.h` and `include/abi/input.h`. The shared desktop message contract in `include/abi/desktop.h` defines userspace window, input, clipboard, and audio request envelopes; it is not a syscall or production service. These contracts do not grant userspace direct hardware access.

## Current status

The repository has kernel-side process/address-space/syscall foundations, a kernel ELF loader (pros_elf_load*), and a kernel /init image admission/loading path. These are low-level primitives, not a complete userspace exec/service-launch path. The current public syscall ABI does not expose process spawn/exec, and the existing service manager is kernel-resident rather than the planned userspace init/service manager. The repository does not yet provide a verified userspace display/input service, Xorg/Wayland runtime, or XFCE runtime. Desktop Gate G therefore remains incomplete until the userspace lifecycle and real desktop path are implemented and boot-tested.

Documentation and ABI files are never treated as completion. Every milestone requires source recheck, warnings-as-errors build, QEMU runtime verification, regression coverage, and a recheck that no desktop stack entered `kernel/`.

## Desktop Management Layer (DML) — initial code

The first host-testable DML component is in `user/desktop/desktop_manager.c` and
`user/desktop/desktop_manager.h`. It currently provides a bounded desktop
registry, a size-tagged, versioned manifest contract, safe relative entry-point
path validation, required-feature checks, dependency preflight (including
missing dependency and cycle detection), and default-desktop selection.

This is deliberately **not yet a session launcher**: it does not install or
execute packages, spawn processes, connect to a display server, route input, or
claim XFCE/KDE/GNOME support. Those operations must be connected to real
userspace process, package, permission, display, and input services before the
DML can launch a desktop.

When a suitable development environment is available, run the isolated host
unit tests with:

```sh
make desktop-unit-test
```

Run the DML registry and shared desktop ABI host suites together with `make desktop-tests`. They compile isolated host tests and do not build the kernel, create an ISO, or run QEMU. Passing these tests does not prove a production IPC receiver or graphical desktop is running.


## Native `.pxapp` package integration

The native package contract is documented in `docs/NATIVE-PXAPP-PACKAGE-FORMAT.md`. The existing DML is only a bounded registry/preflight component; it does not inspect or install package archives and does not launch processes. General spawn/exec, trusted package admission, transactional package storage, and a verified desktop/runtime are still missing. A `.pxapp` build must contain a native ProsenjitOS ABI executable, not the existing Tauri/GTK/WebView host binary. Folder Sync support remains blocked until a native implementation and end-to-end install/launch/sync test exist.
