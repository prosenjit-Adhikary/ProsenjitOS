# ProsenjitOS Desktop Architecture Foundation — Part 1

**Status:** architecture and ABI contract foundation only. This document does not claim a running desktop session, production window server, or Windows application compatibility.

## Architecture invariants

1. The target is one ProsenjitOS desktop with a shared shell, launcher, taskbar, and window-management experience.
2. Native ELF applications and supported Windows PE applications retain separate execution subsystems and ABI semantics. Only presentation and desktop services are shared.
3. DML, shell, window manager/compositor, application runtimes, compatibility libraries, and desktop policy remain user-space components.
4. Kernel-core owns generic process/address-space isolation, syscalls, IPC primitives, capability enforcement, VFS, and narrowly scoped device interfaces. It must not contain the shell, compositor, Win32/NT runtime, or desktop policy.
5. Shared desktop messages are untrusted. Validate transport length, version, structure size, flags, reserved values, enums, arithmetic bounds, handles, and caller authority before state changes.
6. A header, host model, design document, or unit test is not evidence of a working desktop. Runtime claims require reproducible boot-to-session and interaction tests.

## Target architecture

```text
                     ProsenjitOS Desktop
           Shell / launcher / taskbar / window manager
                               |
             Shared Desktop Integration Protocol
       Window lifecycle | display | keyboard/pointer | clipboard | audio
                 /                              \
                /                                \
       Native Application                 Windows Application
       ELF / native ABI                    PE / Win32-NT subset
              |                                   |
       Native Subsystem                   Windows Subsystem
              \                                   /
               \                                 /
               Common brokered user-space services
                    VFS / IPC / package service
                               |
                    Stable kernel-user ABI
                               |
             Native Graphics & Hardware Stack
          display backend / input / audio / drivers
                               |
                        ProsenjitOS kernel
```

This is a target dependency map, not a claim that every component exists. Prefer mature Xorg/X11 or Wayland components and an existing environment such as XFCE when their dependencies can be supported; do not invent a compositor as a shortcut around missing OS services.

## Current source status

| Component | Status | Limitation |
|---|---|---|
| Desktop session | Partial / unverified | The desktop plan exists, but no verified Xorg/Wayland session or XFCE boot-to-desktop path is established. |
| DML | Partial | `user/desktop/desktop_manager.c` provides bounded registry/manifest preflight and selection. It does not install packages, spawn processes, supervise a real session, or launch a desktop. |
| Shared desktop protocol | Contract foundation | `include/abi/desktop.h` defines versioned, size-tagged window, input, clipboard, and audio envelopes with host validators. It is not a syscall, authenticated IPC receiver, compositor, or service. |
| Display/input | Partial | Existing display/input ABI and kernel/device foundations are lower-level contracts and primitives; a complete authenticated userspace route into a running desktop is not verified. |
| Native application path | Partial | Kernel ELF/process foundations exist, but general userspace spawn/exec and complete service startup remain incomplete as documented in `user/README.md`. |
| Windows application path | Not implemented end-to-end | Format recognition and architecture documents do not provide a PE loader, DLL resolver, Win32/NT runtime, or application compatibility. |
| Window server, clipboard, audio | Not implemented end-to-end | ABI envelopes do not implement a production compositor, clipboard service, audio backend, or frame-presentation path. |

Update these statuses only after rechecking source and exact-head runtime evidence.

## Ownership and security boundaries

- **Kernel core:** generic scheduling, process/address spaces, validated user-copy, syscalls, IPC primitives, capability/handle enforcement, VFS, and device access. No desktop shell or compatibility runtime.
- **Native Subsystem:** native ELF execution and native libraries/SDK, using a documented process-start contract.
- **Windows Subsystem:** separately scoped PE/DLL/API compatibility for explicitly tested applications. Never load Windows kernel drivers into kernel-core.
- **Shared Desktop Integration:** window ownership, focus, input routing, presentation coordination, clipboard policy, and audio client/session policy in user space.
- **DML:** desktop metadata, dependency preflight, selection, and future lifecycle orchestration through trusted process/service interfaces. Manifests cannot self-attest trust.
- **Device services:** privileged hardware access remains behind kernel/device broker boundaries. Applications do not receive unrestricted framebuffer, MMIO, or device access.

Native and Windows applications share presentation, not loader state, API semantics, or authority. Peer identity must come from authenticated IPC/kernel metadata, never from a PID or subsystem label supplied in an untrusted message. Every operation must check live ownership, handle generation, rights, and lifecycle state. Disconnect/exit must revoke associated resources.

## Shared desktop ABI v1

The public contract lives in `include/abi/desktop.h`:

- Fixed-width fields and a versioned, size-tagged message header.
- Bounded window geometry, clipboard payloads, audio payloads, and total message size.
- Typed envelopes for window create/destroy/move/resize/focus, key/pointer input, clipboard read/write, and audio submission.
- Exact known v1 typed-structure sizes; unknown flags and non-zero reserved fields are rejected.
- Received transport length must equal declared structure size plus payload size. Transport code must establish that the complete fixed header is present before inspecting it.
- Window IDs are service-owned: create requests use ID zero; existing-window operations require non-zero IDs. ABI v1 defines no window flags, so non-zero values are rejected.
- Key events require exactly one press/release edge. Repeat is valid only with key press. Pointer relative coordinates are signed deltas; otherwise coordinates are absolute.
- Clipboard MIME values are a bounded enum. Clipboard access still requires service-side authorization and quotas.
- Audio submission validates sample rate, channels, format, frame count, payload size, and overflow bounds.

The ABI is a message contract, not a syscall. A production receiver must repeat validation and enforce authenticated peer identity, ownership, capabilities, and quotas. Unsupported frame presentation and audio-control operations must fail closed until implemented.

## Lifecycle and errors

Target lifecycle: discover package metadata with bounded parsing; verify provenance and policy; preflight dependencies; start an isolated process with approved capabilities once a safe spawn/service path exists; register windows; route input only to a live authorized focused window; revoke handles and clean resources on disconnect/exit. Use stable errors for malformed/unsupported requests, denied authority, stale/missing handles, exhaustion, timeout, and I/O failure. Never silently fall back across native and Windows ABIs.

## Part 1 acceptance

- [ ] DML registry host tests pass.
- [ ] Shared desktop ABI positive/negative host tests pass with C11, pedantic warnings-as-errors.
- [ ] Desktop scripts pass shell syntax validation.
- [ ] CI path classification selects desktop contract tests for ABI/header/test/script changes.
- [ ] Kernel/ISO build and existing ISO QEMU and native BIOS QEMU gates pass when selected.
- [ ] Security architecture checks pass.
- [ ] No desktop shell, compositor, DML policy, or compatibility runtime has entered kernel-core.
- [ ] No desktop runtime or hardware success is inferred from host tests.

A host-test pass does not prove a GUI, compositor, physical keyboard/pointer delivery, audio playback, or Windows compatibility. Those are separate downstream gates.

## Related documents

- [Desktop implementation plan](DESKTOP-IMPLEMENTATION-PLAN.md)
- [User-mode architecture and runtime gaps](../user/README.md)
- [Project structure and ownership](PROJECT-STRUCTURE.md)
