# ProsenjitOS User Mode

User-mode programs and services are outside the kernel image.

## Desktop path

ELF loader -> process creation -> init/service manager -> display/input service boundary -> existing Xorg/X11 or Wayland -> XFCE session -> desktop applications.

The versioned display/input contracts live in `include/abi/display.h` and `include/abi/input.h`. The shared desktop message contract in `include/abi/desktop.h` defines userspace window, input, clipboard, and audio request envelopes; it is not a syscall or production service. These contracts do not grant userspace direct hardware access.

## Current status

The repository now has kernel-side process/address-space/syscall foundations, a kernel ELF loader (pros_elf_load*), a signed `/init` image admission/loading and installation path, and kernel process-lifecycle syscalls for SPAWN, WAIT, TERMINATE, cleanup retry, and EXIT. The pointer-free v1 SPAWN request ABI is defined in `include/abi/process.h`; these syscall handlers and ABI contracts do **not** by themselves provide a production userspace launcher. The kernel already constructs the first CPL3 IRET frame in `thread_init_user()` and `process_spawn_path()` loads, authorizes, creates, publishes, and enqueues a child user thread; `pros_init_start()` uses the same user-thread construction for signed `/init`. The production application-publisher trust store currently has zero provisioned keys, so production `process_spawn_path()` correctly rejects all app manifests with an unknown publisher; the host-only deterministic test key is not compiled into production. Do not generate or embed a replacement key to bypass this gate. What remains unproven is an end-to-end QEMU runtime test of the general SPAWN syscall creating and running a child process; that positive test requires owner-approved publisher public-key provisioning and a matching externally held signing key. A production `/init` ELF, owner-signed release-manifest provisioning, and a userspace init/service supervisor remain incomplete gates. The existing service manager is kernel-resident. The repository does not yet provide a verified userspace display/input service, Xorg/Wayland runtime, or XFCE runtime. Desktop Gate G therefore remains incomplete until the userspace lifecycle and real desktop path are implemented and boot-tested.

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
