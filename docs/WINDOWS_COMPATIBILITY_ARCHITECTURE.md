# Windows Compatibility Architecture Decision

Status: Accepted as the implementation direction for ProsenjitOS Phase 2
Scope: x86-64 PE/Win32 user-mode application compatibility

## Decision

Use a **native-first, Wine-informed user-mode compatibility architecture**.

ProsenjitOS remains its own operating system with its own kernel, scheduler,
memory manager, VFS, IPC, security model, and native syscall ABI. Windows
applications run as PE processes. Their imported Windows DLL APIs are
implemented by compatibility modules which translate Windows semantics into
ProsenjitOS native services.

This is API/ABI compatibility, not Linux syscall emulation and not a Windows
kernel replacement.

## Call path

Typical Win32 call:

    Windows application
      -> imported Win32 DLL (for example kernel32/kernelbase)
      -> Windows API implementation / validation / object conversion
      -> ntdll-compatible Native API shim where required
      -> ProsenjitOS native syscall ABI
      -> native kernel subsystem (process, memory, VFS, IPC, etc.)

A Windows API that can be served entirely in user mode stays in the
compatibility runtime. Calls needing privileged or shared kernel state cross
the native syscall boundary. Do not add a syscall for every Win32 function.

## Reuse strategy

1. **Wine is the primary architectural and implementation reference.**
   Evaluate individual user-mode DLL/API components and their dependencies.
   Reuse or port suitable components only after checking the exact source
   license, build dependencies, platform assumptions, and required Unix
   interfaces. Do not import Wine's Unix host backend unchanged.
2. **ReactOS is a secondary reference** for NT object semantics, ABI details,
   API behaviour, and tests. Do not copy GPL-licensed code into the project
   without an explicit licensing decision.
3. **WinDurango / XValkyrie are not the foundation.** They translate Xbox
   platform APIs to Windows/Linux host APIs; their direction and target API
   surface do not match Windows application compatibility on ProsenjitOS.
   They may be consulted for isolated shim/dispatch patterns only.
4. Keep graphics translation (for example Direct3D-to-Vulkan) as a separate
   subsystem. It is not part of the generic Win32-to-native syscall path.

## Native fast path and DLL policy

- DLL compatibility remains supported; do not remove DLLs from the design.
- Ship/load only the compatibility DLLs required by an application.
- A compatibility DLL may implement an API itself, forward to another
  compatibility module, or call a native ProsenjitOS service.
- When semantics match exactly, use a direct native fast path; retain a
  compatibility wrapper where Windows error codes, handles, flags, object
  lifetime, synchronization, or edge-case behaviour differ.
- Avoid repeated user/kernel crossings and unnecessary server round trips.
- Never expose raw native kernel object pointers as Windows HANDLE values.
  Use a validated per-process handle/object translation layer.
- Unsupported APIs and API-set contracts must fail closed; do not silently
  bind to an unrelated export.

## Implementation order

1. Stabilize PE image, relocation, import, module ownership, and rollback
   primitives already under development.
2. Define a versioned Windows-to-native ABI contract and per-process HANDLE,
   status/error, object, and synchronization mapping.
3. Complete bounded DLL dependency snapshot, security admission, mapping,
   import binding, and atomic process publication.
4. Implement a small vertical slice: ntdll startup/runtime essentials,
   kernelbase/kernel32 file APIs, memory APIs, thread/process basics, and
   synchronization. Back them with native kernel services.
5. Add user32/GDI, registry, sockets, COM, multimedia, and graphics in
   independently testable groups.
6. Add compatibility tests using Windows API conformance cases and real
   applications. Measure syscall count, context switches, CPU time, and
   memory overhead before optimizing.

## Non-goals and safeguards

- Do not make the ProsenjitOS kernel adopt the Windows NT syscall ABI wholesale.
- Do not claim broad Windows compatibility until end-to-end application tests
  pass.
- Do not merge or weaken the existing Draft PR as part of this architecture
  decision.
- Keep all third-party notices and comply with each component's license.
- Preserve the native application ABI and native process path.

## Rationale

This keeps ProsenjitOS native and avoids rebuilding every Windows-facing
component from scratch. Wine provides the closest mature body of user-mode
Windows API compatibility work; ReactOS supplies useful NT behaviour
references. A native backend tailored to ProsenjitOS avoids carrying an
unneeded Linux host layer and allows common calls to take a short path into
native services. Lower runtime overhead is a design target to be measured,
not an assumed result.
