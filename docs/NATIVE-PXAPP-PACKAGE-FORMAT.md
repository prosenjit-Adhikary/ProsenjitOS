# Native ProsenjitOS Application Package (.pxapp)

**Status:** Version 1 package-format proposal; installer/runtime implementation is not complete.
**Scope:** Native x86-64 ProsenjitOS applications only. This is not a Linux Flatpak/AppImage, Windows installer, driver package, or compatibility container.

## 1. Goals and non-goals

A `.pxapp` is a versioned, inspectable package containing one native ProsenjitOS application, its immutable payload, and metadata needed by the native application manager. The package format must not imply that an application can run merely because it can be parsed or installed.

- The package must target an explicitly declared ProsenjitOS ABI and architecture.
- The package must not contain kernel modules, arbitrary install scripts, privileged hooks, or implicit driver activation.
- Package parsing and installation must be bounded, deterministic, fail-closed, and recoverable after interruption.
- Native ELF loading, process creation, permissions, and runtime launch remain separate gates.
- No Linux/Windows runtime is bundled or emulated by this format.

## 2. Container and layout

Version 1 uses a POSIX USTAR archive with the `.pxapp` filename suffix. The archive must contain exactly one root manifest and a payload tree:

```text
<package>.pxapp
├── manifest.json
├── payload/
│   ├── bin/
│   │   └── <application executable>
│   └── share/
│       ├── applications/
│       │   └── <application desktop entry>
│       └── icons/
│           └── <application icon>
└── META/
    ├── manifest.sha256
    └── manifest.ed25519   (required for trusted/release packages)
```

The archive is a transport container, not an executable. The installer must never execute archive members, package scripts, symlinks, hardlinks, devices, FIFOs, sparse files, or path names supplied by the archive.

## 3. Manifest contract

The UTF-8 JSON manifest is versioned and has these required top-level fields:

- `format`: exact string `prosenjitos-pxapp`
- `format_version`: integer `1`
- `id`: reverse-DNS application identifier (for example `com.prosenjit.folder-sync`)
- `name`: display name
- `publisher`: human-readable publisher identity
- `signing_key_id`: 32-character lowercase key fingerprint; `null` only for unsigned development fixtures
- `signature_algorithm`: exact value `ed25519`
- `version`: semantic version string
- `architecture`: exact target (initially `x86_64`)
- `abi`: exact native ABI identifier (initially `prosenjitos-native-1`)
- `entry_point`: normalized relative path to the native ELF executable under `payload/`
- `dependencies`: bounded array of package IDs and version constraints
- `permissions`: bounded list of requested capabilities; requests are not grants
- `files`: bounded inventory of payload paths, byte lengths, and SHA-256 digests

Unknown required fields, duplicate JSON keys, invalid UTF-8, duplicate archive paths, absolute paths, dot/dot-dot components, backslashes, path traversal, integer overflow, excessive entry counts/sizes, and unsupported ABI/architecture must be rejected. Optional metadata may be ignored only when explicitly marked optional by the schema.

The manifest bytes are canonicalized for signature verification. The SHA-256 inventory binds every regular payload file to its exact content. The signature covers the exact canonical manifest bytes; because the manifest contains every payload digest, it transitively authenticates the payload.

## 4. Trust and security policy

- Trusted/release packages require an Ed25519 signature from a key in the ProsenjitOS package trust store.
- A checksum is an integrity check, not publisher authentication.
- Unsigned development packages may be accepted only through an explicit developer-mode policy with a visible warning; they must never silently receive release trust.
- Signature verification must use the existing security signature-authority boundary. Do not add a second cryptographic implementation or trust caller-supplied `signature_valid` metadata.
- Unknown keys, malformed signatures, unsupported algorithms, digest mismatch, and trust-store errors fail closed.
- Requested permissions are reviewed by the native permission broker and never become grants solely because they appear in the manifest.
- Package extraction must occur in a private staging area with checked paths, bounded resource use, no-follow semantics, and no writes outside the staging root.

## 5. Installation lifecycle

The target transaction is:

1. Inspect container bounds and exact format.
2. Validate manifest schema, package identity, architecture, ABI, dependency constraints, and resource limits.
3. Verify every payload digest and package signature/trust policy.
4. Resolve dependencies from configured native package sources only.
5. Stage immutable payload under a package-specific temporary directory.
6. Preflight destination permissions, available space, conflicts, and application identity.
7. Atomically activate the staged version and update the application registry.
8. Preserve the prior known-good version until the new version passes post-install validation.
9. On interruption or failure, recover from the transaction journal or restore the previous active version.
10. Uninstall only files owned by the package; preserve user data unless the user explicitly requests its removal.

No transaction may publish a launchable registry entry before validation and activation complete. Repeated install/update/uninstall operations must be idempotent.

## 6. Desktop Manager integration

The existing `user/desktop/desktop_manager.[ch]` is a bounded metadata registry and dependency preflight component. It is not a package installer or process launcher. The package manifest must map to the existing DML identity, entry-point, dependency, and feature concepts without treating DML registration as proof of package trust or executable readiness.

The package manager and DML must remain separate components:
- package manager owns container inspection, trust, staging, transaction, file ownership, update, rollback, and uninstall;
- DML owns validated application metadata, desktop selection, and eventual launcher registration;
- process/runtime services own admission, ELF loading, spawn, supervision, and exit status;
- security broker owns capability decisions.

## 7. Folder Sync target

Folder Sync's existing Windows/Linux/macOS Tauri application is not automatically a native ProsenjitOS application. The native target requires a separately built native x86-64 executable using a supported ProsenjitOS ABI/SDK and supported OS services. Tauri's WebView, GTK, WebKitGTK, Flatpak, AppImage, macOS, and Windows packaging layers are not dependencies of the native `.pxapp`.

The first deliverable is a native console/service test application and package fixture. Folder Sync integration follows only after native file I/O, directory traversal, hashing, process launch, networking, background service lifecycle, and required UI/notification interfaces are available and tested. Do not advertise Folder Sync as runnable on ProsenjitOS until an actual install-and-sync QEMU/runtime test passes.

## 8. Implementation gates

- [ ] Freeze the schema and canonical JSON rules with positive/negative fixtures.
- [ ] Implement a host-side package inspector/fixture generator; test malformed USTAR, duplicate paths, traversal, link/device entries, truncation, oversized entries, and digest mismatch.
- [ ] Implement a freestanding/native package parser or a reviewed bounded archive library; do not trust the host-side tool as the OS security boundary.
- [ ] Connect package verification to the existing Ed25519 signature-authority API and trust store.
- [ ] Implement dependency resolution against native sources.
- [ ] Implement staged install, journal, atomic activation, rollback, update, and uninstall ownership.
- [ ] Add DML registration only after successful activation.
- [ ] Complete general native spawn/exec, process supervision, and ELF launch prerequisites.
- [ ] Add permission prompts/capability enforcement and app sandbox policy.
- [ ] Build a native Folder Sync implementation or native port; do not package the Tauri host binary as if it were a ProsenjitOS executable.
- [ ] Verify install, launch, sync, update, rollback, and uninstall on exact ProsenjitOS QEMU/runtime builds.

## 9. Current implementation boundary

At specification creation, the repository has a DML registry/preflight and native ELF/process foundations, but no general spawn/exec path, production package installer, transactional package store, or verified graphical desktop. This document is a design contract only. Every checkbox above remains open until source, tests, and exact-head CI/QEMU evidence demonstrate completion.
