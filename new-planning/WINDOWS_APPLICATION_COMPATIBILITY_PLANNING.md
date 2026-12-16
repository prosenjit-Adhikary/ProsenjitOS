# Windows Application Compatibility — Planning Record

**Project:** ProsenjitOS  
**Status:** Planning only; this is not implementation authorization.  
**Target direction:** Windows application compatibility is planned for ProsenjitOS 1.1. ProsenjitOS 1.0 remains focused on the native operating system.  
**Scope:** Windows applications, user-space APIs, filesystem namespace, registry, DLL loading, runtimes and installers. Windows driver compatibility is explicitly deferred to a later, separately planned phase.

## 1. Goals and principles

The goal is to let users install and run a broad range of Windows applications on ProsenjitOS without turning ProsenjitOS into Windows or replacing its native kernel.

1. Keep the ProsenjitOS kernel and native services authoritative.
2. Implement Windows compatibility as a distinct subsystem.
3. Preserve observable Windows API and NT semantics; do not blindly substitute syscall numbers.
4. Provide a coherent Windows-visible filesystem, registry, runtime and installer environment.
5. Support application-local DLLs as well as centrally managed system components.
6. Make installation, repair, update and uninstall recoverable.
7. Isolate applications when dependencies or compatibility settings conflict.
8. Measure compatibility by tested application/API/runtime coverage; do not promise that every Windows application works.
9. Do not load Windows kernel drivers during this application-compatibility phase.

## 2. Proposed logical architecture

- **Windows Environment Manager:** owns Windows-compatible environments and configuration.
- **Drive and Path Namespace Mapper:** exposes logical drive letters and maps Windows paths to controlled native storage.
- **Windows Filesystem Compatibility Layer:** provides Windows-visible path, file-sharing, locking, metadata and error semantics.
- **PE and DLL Loader:** loads supported PE executables and DLLs, resolves imports/exports, relocations and loader rules.
- **Win32 / NT API Compatibility Services:** implements supported Windows API behaviour and maps it to native ProsenjitOS services.
- **Registry Compatibility Service:** provides registry APIs, hives, views, access checks, persistence and recovery.
- **COM and Component Activation Service:** provides COM/OLE activation and registration required by supported applications.
- **Runtime Package Manager:** manages supported .NET, Visual C++ and other runtime components.
- **Windows Installer Compatibility Manager:** supports selected EXE installer technologies and MSI semantics.
- **Application Profile and Isolation Manager:** manages per-app overrides, dependency selection, permissions and optional isolated environments.
- **Compatibility Diagnostics:** records missing APIs, DLL resolution failures, unsupported installer actions and workarounds.

These are logical responsibilities only. Process boundaries, kernel interfaces, implementation language and source-tree layout remain undecided.

## 3. Virtual C: drive and Windows path namespace

Applications commonly assume a Windows drive-letter namespace, especially C:. ProsenjitOS should expose a virtual C: drive inside each Windows-compatible environment.

The virtual C: drive must not mean renaming the ProsenjitOS system partition or making the native root filesystem appear as Windows. It is a compatibility namespace backed by a controlled native directory or storage volume.

Illustrative mapping:

- Windows-visible path: C:\Program Files\Example\app.exe
- Possible native backing path: /compat/windows/default/drive_c/Program Files/Example/app.exe

The native backing path is an implementation detail and must not leak into Windows API results unless an API explicitly exposes a native path to a ProsenjitOS process.

The path layer must plan for:

- Drive-letter and mount-point mapping.
- Backslash/slash normalization.
- Case-insensitive Windows lookup while preserving stored spelling.
- Unicode and long-path handling.
- Dot and dot-dot normalization.
- UNC paths and network shares in a later capability stage.
- Environment-variable expansion where required.
- File attributes, timestamps and Windows-compatible error mapping.
- File sharing modes, byte-range locks and delete-pending semantics.
- Reparse points, junctions and symbolic-link compatibility where required.
- Alternate data streams only where an application/runtime requires them.
- Strict confinement so path traversal, malformed paths or crafted reparse points cannot escape the environment's permitted roots.

Do not assume the host filesystem has Windows case or sharing semantics. The compatibility layer must provide required behaviour explicitly.

## 4. Proposed Windows-visible directory layout

This is a target namespace; it does not mean every directory must be populated in the first release.

~~~text
C:\
├── Windows\
│   ├── System32\
│   ├── SysWOW64\
│   ├── WinSxS\
│   ├── Fonts\
│   ├── INF\
│   ├── Temp\
│   └── Microsoft.NET\
├── Program Files\
│   └── Common Files\
├── Program Files (x86)\
│   └── Common Files\
├── ProgramData\
└── Users\
    ├── <User>\
    │   ├── AppData\
    │   │   ├── Local\
    │   │   ├── LocalLow\
    │   │   └── Roaming\
    │   ├── Desktop\
    │   ├── Documents\
    │   └── Downloads\
    └── Public\
~~~

Proposed conventions:

- Program Files: default destination for 64-bit applications.
- Program Files (x86): default destination for 32-bit applications on a 64-bit environment.
- ProgramData: machine-wide application data.
- AppData\Local: per-user local data and caches.
- AppData\LocalLow: lower-integrity application data where applicable.
- AppData\Roaming: per-user roaming-style configuration.

Installers must be allowed to request supported custom destinations. The compatibility layer must not silently rewrite every installer-selected path.

## 5. C:\Windows and system components

C:\Windows is a compatibility namespace, not a complete Windows installation.

- System32 should expose supported 64-bit system DLLs and components.
- SysWOW64 should expose supported 32-bit components for 32-bit applications on a 64-bit environment.
- WinSxS-style component storage should support side-by-side component identities and versions where required.
- Fonts, Temp, INF and runtime directories should exist when their features are implemented.
- System components should be implemented by ProsenjitOS, obtained from appropriately licensed redistributables, or supplied through another legally permitted source.
- Do not copy an entire Windows system directory and assume it is a compatible or supportable solution.
- Do not overwrite shared system DLLs when an application installs a private DLL.

The component store needs versioning, integrity checks, dependency metadata and safe servicing. DLL search order and application-local DLL precedence must be deliberate and tested.

## 6. Registry compatibility

The registry must be a first-class compatibility service, not an ad-hoc collection of text configuration files.

Required Windows-visible roots:

- HKEY_LOCAL_MACHINE
- HKEY_CURRENT_USER
- HKEY_CLASSES_ROOT
- HKEY_USERS
- HKEY_CURRENT_CONFIG

Planning requirements:

- Implement registry APIs used by supported applications/installers: key creation/opening, value query/set, enumeration, deletion and notifications.
- Support string, expandable string, multi-string, DWORD, QWORD and binary values.
- Provide 32-bit and 64-bit registry views and required WOW64 redirection.
- Define per-machine and per-user hive storage and loading.
- Map Windows access checks to ProsenjitOS security policy.
- Support concurrent access, durable updates and well-defined transactions.
- Ensure crash recovery; provide backup/restore and safe uninstall cleanup.
- Define how HKEY_CLASSES_ROOT is composed from user and machine class registrations.
- Treat COM registration, file associations, services and installer metadata as registry consumers.

The backing database format is an open decision. Select it only after evaluating atomicity, recovery, concurrency, migration, access control and compatibility.

## 7. PE loader, DLL loading and API semantics

Applications may ship private DLLs. The platform should load those DLLs when Windows loader rules select them, rather than requiring every application DLL to be installed globally.

Planning requirements:

- PE executable and DLL loading for supported architectures.
- Import/export resolution, relocations and required loader metadata.
- Explicit 32-bit and 64-bit process support and a defined WOW64-style strategy.
- Windows DLL search-order compatibility, including application-local DLLs, system DLLs, Known DLLs and configured search paths.
- Side-by-side assembly and manifest handling where required.
- Delay-loaded imports and forwarded exports where required.
- Windows-compatible module identity and error reporting.
- API-set and other loader contracts where required by target applications.
- DLL version selection and per-application overrides without uncontrolled global replacement.

A Windows syscall must not be treated as a simple syscall-number substitution. The compatibility layer must preserve observable Windows API/NT semantics—structures, handles, object lifetime, synchronization, status codes, access checks and error behaviour—then implement operations using native ProsenjitOS services where possible. Some Windows behaviours need a compatibility service rather than a one-to-one native syscall.

## 8. Runtime and dependency installation

Applications may require runtimes that are not bundled with the application. ProsenjitOS should provide an installable runtime package manager with a familiar installation experience.

Candidate runtime families:

- .NET Framework-compatible components.
- Versioned modern .NET runtimes.
- Microsoft Visual C++ runtime families.
- DirectX-related compatibility components.
- Java Runtime Environment.
- Other application-specific redistributables after compatibility and licensing review.

Requirements:

- Detect prerequisites from installer metadata where possible.
- Allow applications to request specific runtime versions.
- Keep side-by-side versions when applications require different versions.
- Distinguish application-local runtime files from shared machine-wide packages.
- Track package ownership, version, architecture, dependencies and licensing.
- Support install, repair, update, rollback and uninstall.
- Do not assume a runtime is compatible merely because its files can be copied into the environment.
- Do not download or redistribute proprietary runtime packages without checking applicable licence and distribution terms.

## 9. Installer compatibility

Initial installer technologies to investigate:

- Native Windows EXE installers.
- MSI / Windows Installer packages.
- Inno Setup.
- NSIS.
- InstallShield after the basic installer model is stable.

The installer manager should provide a consistent lifecycle:

1. Inspect installer format, architecture, signature and metadata.
2. Identify prerequisites and runtime dependencies.
3. Create or select the target Windows environment.
4. Resolve destination paths and user/machine install scope.
5. Run the installer under the compatibility layer.
6. Track files, registry entries, shortcuts and package registrations.
7. Verify installation and report unsupported actions.
8. Commit the installation record only when required steps succeed.
9. Roll back changes when safe and possible if installation fails.

Also plan repair, modify, update and uninstall. Do not promise perfect rollback for arbitrary third-party installers; define the transaction boundary and recovery behaviour.

## 10. Shared environment and application isolation

Current proposal: one shared Windows-compatible environment per user or system installation, with optional application-specific compatibility profiles.

Shared environment provides:

- One logical C: namespace.
- Shared supported system components.
- Shared registry services and common runtime packages.
- Consistent user profiles and common application locations.

Application profiles provide:

- DLL overrides and private dependency selection.
- Environment variables and compatibility flags.
- Per-application registry overrides where justified.
- Application-specific working directories and permissions.
- Diagnostics and reproducible compatibility settings.

Optional isolated environments may provide a separate C: mapping, registry state and runtime set for applications that conflict or require incompatible versions.

Isolation must be designed as a security boundary, not merely as a directory naming convention. Define process, filesystem, registry, IPC and credential boundaries before treating an environment as sandboxed.

## 11. COM and other Windows facilities

Many applications rely on facilities beyond ordinary DLL loading. Evaluate these explicitly:

- COM/OLE activation, class registration, apartments and marshaling.
- File associations, shell verbs and URL handlers.
- Windows service APIs and service-control semantics.
- Named pipes, shared memory, events, mutexes, semaphores and wait semantics.
- User profiles and known-folder APIs.
- Environment variables and process creation semantics.
- Time, locale, code pages, fonts and text rendering.
- Networking APIs and name resolution.
- Audio, graphics and input APIs.
- Installer custom actions and application update services.

Each facility needs a compatibility matrix showing implemented, partial, unsupported and security-restricted behaviour.

## 12. Security and reliability

- Keep Windows applications in user mode unless a separately reviewed design requires otherwise.
- Map Windows access checks to ProsenjitOS security primitives; do not bypass native security.
- Protect system component directories and shared runtime packages from unprivileged modification.
- Validate installer signatures and package provenance where possible.
- Prevent DLL search-order hijacking and path traversal.
- Apply resource limits and process isolation.
- Ensure a crashing or malformed application cannot corrupt the native kernel or shared registry state.
- Maintain diagnostics without leaking secrets.
- Treat compatibility overrides as explicit, auditable policy.

## 13. Compatibility testing strategy

Build a test matrix before claiming application support. Test at least:

- 64-bit and 32-bit PE applications.
- Applications with private DLLs and applications requiring shared system DLLs.
- Applications with multiple Visual C++ runtime versions.
- .NET Framework-dependent and modern .NET-dependent applications.
- Applications using registry reads/writes and COM activation.
- Applications using long paths, Unicode paths, file locks and shared files.
- EXE and MSI installation, upgrade, repair and uninstall.
- Multiple users and multiple application profiles.
- Failure injection: interrupted install, registry write failure, disk full and process crash.
- Security tests for path traversal, DLL hijacking, permissions and environment escape.

Track compatibility by application and feature, not with a blanket claim that all Windows applications work.

## 14. Explicitly deferred: Windows drivers

Windows driver compatibility is out of scope for this planning phase and must not be started alongside application work.

A later driver plan will need a separate architecture for driver models, kernel interfaces, I/O request handling, PnP, power management, signing/trust, isolation and crash containment. User-mode and kernel-mode driver support must be assessed separately.

For the current application phase:

- Do not load Windows kernel drivers.
- Do not translate WDM/KMDF driver calls as if they were ordinary application APIs.
- Prefer ProsenjitOS-native drivers for hardware.
- If an application depends on a Windows driver, report that dependency as unsupported until the driver phase is designed.

## 15. Open decisions before implementation

1. Is the first supported environment per-user, system-wide, or both?
2. What is the native backing-store layout, and are multiple virtual drives needed initially?
3. What registry database, hive persistence and transaction model should be used?
4. Which PE architectures will be supported first, and what is the 32-bit strategy?
5. What is the initial Win32 and NT API coverage contract?
6. What are the DLL search-order, Known DLL, API-set and side-by-side rules?
7. What is the COM activation and registration scope?
8. What are the runtime package sources, version policy and licence requirements?
9. What is the installer execution, ownership and rollback model?
10. What are the shared/isolated environment defaults and security boundaries?
11. What diagnostics format and test-suite ownership will be used?
12. Which application families define the first practical compatibility target?

## 16. Planning sequence

This is a planning sequence, not implementation authorization:

1. Freeze application compatibility goals and non-goals.
2. Define Windows environment lifecycle and virtual drive semantics.
3. Specify path, filesystem and user-profile behaviour.
4. Specify registry hives, views, access control and persistence.
5. Specify PE/DLL loading and module resolution.
6. Define the first Win32/NT API compatibility contract.
7. Define COM and other shared Windows facilities.
8. Define runtime package management and licensing policy.
9. Define installer lifecycle, ownership tracking and recovery.
10. Define isolation, security and diagnostics.
11. Create a compatibility matrix and test strategy.
12. Review and approve the design before splitting it into implementation milestones.

## 17. Current agreed direction

- This work is planning for Windows application compatibility, not driver implementation.
- ProsenjitOS remains a native operating system; Windows compatibility is a separate subsystem.
- Windows applications should see a coherent virtual C: drive and familiar Windows directory layout.
- Application-provided DLLs should remain application-local where Windows loader rules expect them.
- Shared Windows-compatible system components and runtimes should be managed centrally and versioned.
- Registry compatibility is a required service.
- Runtime prerequisites should be installable and managed by ProsenjitOS.
- A shared default environment with optional per-application isolation is the current proposal, pending design review.
- No implementation should begin solely because an item appears in this planning record; unresolved decisions and compatibility contracts must first be reviewed.
