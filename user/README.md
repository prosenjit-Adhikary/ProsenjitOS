# ProsenjitOS User Mode

User-mode programs and services are outside the kernel image.

## Desktop path

ELF loader -> process creation -> init/service manager -> display/input service boundary -> existing Xorg/X11 or Wayland -> XFCE session -> desktop applications.

The versioned display/input contracts live in `include/abi/display.h` and `include/abi/input.h`. They do not grant userspace direct hardware access.

## Current status

The repository has kernel-side process/address-space/syscall foundations, a kernel ELF loader (pros_elf_load*), a kernel /init image admission/loading path, and a guarded PROCESS_SPAWN V2 path used by the DML native backend. These are low-level primitives, not a general-purpose package-launch or complete userspace service-launch path. The existing service manager is kernel-resident rather than the planned userspace init/service manager. The repository does not yet provide a userspace init/service manager that launches and owns the DML loop as an always-running daemon, a verified userspace display/input service, Xorg/Wayland runtime, or XFCE runtime. Desktop Gate G therefore remains incomplete until the userspace lifecycle and real desktop path are implemented and boot-tested.

Documentation and ABI files are never treated as completion. Every milestone requires source recheck, warnings-as-errors build, QEMU runtime verification, regression coverage, and a recheck that no desktop stack entered `kernel/`.

## Desktop Management Layer (DML) — current implementation boundary

The DML source is in `user/desktop/`. It now includes:

- A bounded desktop registry and versioned, size-tagged manifest contract, with safe relative entry-point validation, required-feature checks, dependency preflight, cycle detection, and default selection.
- A runtime lifecycle manager with bounded event queues and monotonic runtime/session generations.
- Independent session-group managers, opaque session handles, concurrent session isolation, crash monitoring, and an explicit bounded restart policy with caller-supplied cooldown.
- Fail-closed suspend preparation: all active sessions must stop before the group enters SUSPENDED; start/monitor/restart are gated until resume, and a failed stop vetoes suspend. Resume deliberately leaves sessions stopped for the caller to relaunch.
- A native process backend that uses the V2 process-spawn ABI, transfers dedicated STOP/ACK IPC capabilities, detects child exit, retains ownership after failed shutdown, and supports cleanup retry.
- A session-control helper for application STOP handling and ACK retry.
- A supervised service-loop runner that reads kernel monotonic PIT ticks, pumps bounded session monitoring/events, and yields between iterations. Its native clock/yield adapter uses the read-only CPL3 clock syscall (RAX=ticks, RDX=frequency); normal loop exit attempts to stop all owned sessions, while stop failures preserve retryable ownership.

Host DML unit tests and exact-head ISO QEMU / Native BIOS QEMU smoke tests cover malformed-ACK retry, concurrent session isolation, STOP timeout and cleanup retry, CPL3 page-fault child termination, crash monitoring, bounded restart, and resource-baseline restoration. See `docs/DML-SESSION-RUNTIME-STATUS.md` for the exact tested commit IDs and current evidence.

**This is not yet a production desktop launcher or a complete desktop environment.** ProsenjitOS still lacks an authenticated production package trust root/installer, an init-launched always-running userspace supervisor daemon (the service-loop library is implemented but not boot-integrated), suspend/resume integration, and a verified display/input service plus Xorg/Wayland/XFCE runtime. ProsenjitFS does not yet provide an authenticated executable trust database; unknown executable digests must remain quarantined. The native backend and kernel V2 spawn path are foundations, not permission to run arbitrary packages.

Run the isolated host unit tests with:

```sh
make desktop-unit-test
```

The host target does not build the kernel, create an ISO, or run QEMU. Runtime claims require the exact-head boot workflows documented in the DML status report.
