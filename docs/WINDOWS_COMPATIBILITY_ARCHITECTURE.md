# Windows Compatibility Architecture

Status: Accepted architecture for ProsenjitOS Phase 2
Scope: x86-64 PE/Win32 user-mode application compatibility

## Core decision

ProsenjitOS uses a **native-first, DLL-compatible Windows Runtime**.

The system has two cooperating paths: native ProsenjitOS implementations
for APIs that can be handled directly, and a DLL compatibility runtime for
Windows applications that require Windows DLL interfaces. DLL functions may
forward to native implementations where semantics match. Keep both paths;
native services remain the foundation.

Wine is not a required dependency or implementation foundation. This does
not change the architecture described here.

## System structure

    Windows Applications (.exe)
      Existing Windows software
              |
              v
    Windows Compatibility Runtime
      PE loader
      Win32 / NT API translation
      DLL compatibility and dependency resolution
              |
        +-----+--------------------+
        |                          |
        v                          v
    Native API path           DLL Runtime
    Direct native services    Load required compatible DLLs
        |                          |
        +------------+-------------+
                     |
                     v
    ProsenjitOS Native Kernel & Services
      Memory | Process | Filesystem | Network
      Graphics | Security | IPC | Synchronization

## Three API implementation modes

1. **Native implementation**
   Implement an API directly in the ProsenjitOS compatibility/native
   service layer when its behavior can be provided correctly without loading
   a separate Windows compatibility DLL. Do not load a DLL solely to wrap
   an already complete native implementation.

2. **Compatibility DLL**
   When an application imports a DLL or requires its module identity,
   exports, initialization, or Windows-specific behavior, load the matching
   ProsenjitOS-compatible DLL. Resolve only required dependencies and keep
   per-process module ownership and lifetime safe.

3. **API forwarding**
   A compatibility DLL export may forward to another compatibility module
   or to a native ProsenjitOS implementation when the Windows contract,
   error/status mapping, handle semantics, lifetime, and edge cases are
   preserved. Otherwise retain a compatibility wrapper.

## DLL and dependency policy

- Do not remove DLL support.
- Do not copy or load every Windows DLL indiscriminately.
- Load only the required, approved DLL dependency set for each application.
- Keep module names, exports, forwarders, API-set contracts, and loader
  semantics coherent for applications.
- Avoid duplicate implementations of the same API where a single
  well-defined implementation and forwarding path is sufficient.
- Do not expose raw kernel pointers as Windows HANDLE values; use validated
  per-process handle/object translation.
- Reject unsupported imports and unresolved API-set contracts safely;
  never bind them to unrelated exports.
- Preserve security admission, bounded dependency discovery, stable image
  backing, and transactional rollback during process creation.

## Native kernel boundary

ProsenjitOS keeps its own kernel, scheduler, memory manager, VFS, IPC,
security model, and native syscall ABI. Windows compatibility code translates
Windows API contracts into native services where appropriate. Do not replace
the ProsenjitOS kernel ABI wholesale with the Windows NT syscall ABI.
User-mode APIs that need no kernel privilege should remain in user mode.

## Implementation sequence

1. Stabilize PE image parsing, relocation, import inventory, module
   ownership, and rollback.
2. Complete bounded DLL dependency snapshot and security admission before
   entering IRQ-disabled process setup.
3. Register EXE and DLL exports, resolve imports/forwarders, build loader
   metadata, and publish the process atomically only after all stages pass.
4. Define and implement per-process HANDLE/object translation, Windows
   status/error mapping, and synchronization semantics.
5. Build a first vertical slice of native APIs and compatible DLL exports
   for process/thread, memory, file, and synchronization behavior.
6. Expand API coverage in independently tested groups: user32/GDI,
   registry, sockets, COM, multimedia, and graphics.
7. Run conformance tests and real Windows application tests; measure
   performance instead of assuming native forwarding is always faster.

## Compatibility and quality requirements

- A Windows application should observe the Windows-facing module and API
  behavior it expects, even when the implementation is native underneath.
- Native and DLL paths must share consistent object, error, and lifetime
  semantics.
- Test both native direct calls and DLL-mediated calls, including forwarding.
- Keep the native ProsenjitOS application ABI and process path unchanged.
- Preserve third-party license notices for any code or definitions reused.
- Do not claim broad compatibility until end-to-end application tests pass.

## Non-goals

- No wholesale Windows NT kernel/syscall replacement.
- No blanket import of all Windows DLLs.
- No duplicate native and DLL implementations without a clear dispatch rule.
- No requirement to use Wine as a dependency or implementation base.
