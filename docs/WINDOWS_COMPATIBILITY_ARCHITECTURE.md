# Windows Compatibility Architecture Decision

Status: Accepted as the implementation direction for ProsenjitOS Phase 2
Scope: x86-64 PE/Win32 user-mode application compatibility

## Decision

Build a **first-party, native-first Windows compatibility runtime** for
ProsenjitOS. Wine is not a runtime dependency, implementation foundation,
or required architectural reference.

ProsenjitOS remains its own operating system with its own kernel, scheduler,
memory manager, VFS, IPC, security model, and native syscall ABI. Windows
applications run as PE processes. First-party compatibility DLLs implement
Windows API contracts and translate required operations into ProsenjitOS
native services.

This is API/ABI compatibility, not Linux syscall emulation and not a Windows
kernel replacement.

## Sources of truth and engineering references

1. Use Microsoft's published Win32/NT API documentation, Windows SDK/WDK
   headers and definitions, PE/COFF specifications, and documented ABI
   contracts as the primary behavioral specifications.
2. Build our own conformance tests, edge-case tests, and application test
   suite. Tests—not assumptions about another compatibility project's
   behavior—determine whether an API is compatible.
3. ReactOS may be consulted selectively as a secondary research reference
   for NT behavior and implementation details. Treat its licensing carefully:
   do not copy GPL-licensed code into ProsenjitOS without an explicit
   licensing decision.
4. Wine is explicitly excluded as a runtime dependency and implementation
   foundation. No Wine code or Unix host backend is required by this design.
5. Xbox-focused projects such as WinDurango/XValkyrie are not the foundation:
   their target API surface and translation direction do not match general
   Windows desktop application compatibility on ProsenjitOS. They may be
   consulted only for isolated, relevant ideas after review.
6. Keep graphics translation (for example Direct3D-to-Vulkan) as a separate
   subsystem, not part of generic Win32-to-native syscall translation.

## Call path

Typical Win32 call:

    Windows application
      -> imported first-party Win32 DLL (for example kernel32/kernelbase)
      -> Windows API implementation / validation / object conversion
      -> first-party ntdll-compatible Native API layer where required
      -> ProsenjitOS native syscall ABI
      -> native kernel subsystem (process, memory, VFS, IPC, etc.)

An API that can be served entirely in user mode stays in the compatibility
runtime. Calls needing privileged or shared kernel state cross the native
syscall boundary. Do not add a syscall for every Win32 function.

## Native fast path and DLL policy

- DLL compatibility remains part of the design.
- Implement and ship only the compatibility DLLs required by supported
  applications; expand coverage by measured demand.
- A compatibility DLL may implement an API itself, forward to another
  first-party compatibility module, or call a native ProsenjitOS service.
- When semantics match exactly, use a direct native fast path; retain a
  compatibility wrapper where Windows error codes, handles, flags, object
  lifetime, synchronization, or edge-case behavior differ.
- Avoid repeated user/kernel crossings and unnecessary service round trips.
- Never expose raw native kernel object pointers as Windows HANDLE values.
  Use a validated per-process handle/object translation layer.
- Unsupported APIs and API-set contracts must fail closed; never silently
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
6. Add API conformance tests and real-application tests. Measure syscall
   count, context switches, CPU time, and memory overhead before optimizing.

## Non-goals and safeguards

- Do not make the ProsenjitOS kernel adopt the Windows NT syscall ABI wholesale.
- Do not depend on Wine or import Wine code as a prerequisite for compatibility.
- Do not claim broad Windows compatibility until end-to-end application tests
  pass.
- Do not merge or weaken the existing Draft PR as part of this architecture
  decision.
- Preserve third-party notices and comply with every source/license used.
- Preserve the native application ABI and native process path.

## Rationale

A first-party implementation gives ProsenjitOS direct control over its
compatibility contracts, kernel integration, security boundaries, and
performance decisions without inheriting another project's runtime or host
backend. The trade-off is substantial implementation and testing effort:
Windows API behavior must be implemented and validated systematically.
Lower runtime overhead is a design target to measure, not an assumed result.
