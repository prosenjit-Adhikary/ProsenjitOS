# ProsenjitOS — Unified Architecture

**Authority:** This file defines the complete target architecture and component ownership.  
**Implementation order:** [MASTER-PLAN.md](MASTER-PLAN.md).  
**Normative contracts and tests:** [TECHNICAL-SPECIFICATION.md](TECHNICAL-SPECIFICATION.md).  
**Status:** Target architecture, not a claim that every layer is implemented.

---

## 1. Architectural vision

ProsenjitOS is one native operating system, one kernel authority, one security model, one desktop/session and one hardware foundation. It has three distinct application execution paths:

- Native ELF applications using the ProsenjitOS ABI.
- Linux ELF applications using a Linux/POSIX compatibility runtime.
- Windows PE32/PE32+ applications using a ProsenjitOS-owned Win32/NT user-mode runtime.

The paths remain semantically separate until they call ProsenjitOS-owned services and kernel primitives. There is no Windows/Linux kernel, no mandatory second OS installation, no full VM as the normal application path, and no Wine runtime dependency. Wine, ReactOS, DXVK, vkd3d-proton and other open projects may be studied as references only; reuse requires separate license, provenance, security and maintenance review.

The design is microkernel-oriented and incremental. The current kernel must not be described as a completed microkernel merely because the target diagram uses that name. Kernel-resident functionality moves to isolated user-space services only after its ABI, ownership, capability boundary, process lifecycle, failure recovery and tests are proven. ProsenjitOS maintains its own product identity: original name, logos, icons, artwork, sounds, themes and package branding; familiar usability patterns do not authorize copying another vendor's protected visual identity.

## 2. Whole-system topology

    APPLICATIONS — UNTRUSTED CLIENTS
      Native ELF / ProsenjitOS ABI
      Linux ELF / POSIX ABI
      Windows PE32/PE32+ / Win32 + NT ABI
                    |
                    v
    SEPARATE LOADERS AND GUEST-SEMANTIC RUNTIMES
      Native ELF loader and native libraries
      Linux ELF startup + Linux syscall/API adapter
      PE loader + DLL/API-set resolver + Win32/NT runtime
      Virtual Windows Registry Engine
                    |
                    v
    SHARED NATIVE USER-SPACE SERVICES AND BROKERS
      Service manager + watchdog
      Process/thread coordination adapters
      Typed objects + guest HANDLE/FD adapters
      VFS + ProsenjitFS + filesystem providers
      IPC endpoints + shared-memory coordination
      Identity/security/policy/file admission/quarantine
      Graphics/display/window/input/clipboard
      Audio/multimedia and networking
      Package/dependency/application manager
      Device manager + device/resource broker
      Health/diagnostics/crash evidence/recovery
                    |
                    v
    PROSENJITOS KERNEL — SINGLE AUTHORITY
      CPU/interrupt/exception entry + privilege transitions
      Scheduler + minimal process/thread primitives
      PMM/VMM/page tables/address-space protection
      Syscall dispatch + validated user memory access
      Capabilities + typed-object enforcement
      Validated IPC + shared-page mapping/revocation
      Interrupt/DMA/IOMMU/device authority
                    |
                    v
    DEVICE-SPECIFIC EXECUTION PATHS
      Native ProsenjitOS drivers (preferred)
      Isolated user-mode driver hosts
      Restricted foreign-driver research host
                    |
                    v
    HAL / BUS / CONTROLLER INTERFACES
      Native storage/network/display/audio/USB providers
                    |
                    v
    CPU / RAM / DISKS / GPU / NIC / USB / PERIPHERALS

This is conceptual, not a fixed call chain. Ordinary application requests do not pass through foreign-driver compatibility. Only device requests may traverse the device broker and a selected driver path.

## 3. Ownership and trust boundaries

### 3.1 Applications and executable runtimes

All applications are untrusted clients. They receive only explicit handles, capabilities, namespaces, permissions and resource budgets.

- **Native path:** Native ELF loader, native libraries, native ABI and native service APIs.
- **Linux path:** Linux ELF startup, guest register/stack/TLS/auxv setup, Linux syscall-number/argument adapter, Linux FD/errno/signal/process semantics.
- **Windows path:** PE32/PE32+ image loader, DLL/API-set resolver, Windows process startup, Win32/NT API contracts, HANDLE/NTSTATUS/LastError/SEH semantics and virtual Registry view.

Executable parsing, image mapping, process launch, API behavior and application compatibility are separate milestones. A valid executable header does not imply a runnable process. A success-returning API stub is not compatibility.

### 3.2 Shared native user-space services

The target user-space services are:
- Service manager and watchdog.
- Process/thread coordination adapters; kernel retains minimal execution authority.
- Typed object and guest HANDLE/FD adapters.
- VFS namespace and filesystem-provider services.
- IPC endpoint and shared-memory coordination.
- Identity, security policy, file admission and quarantine.
- Graphics/display/window/input/clipboard.
- Audio and multimedia.
- Networking and per-application network policy.
- Package, dependency, install/update/uninstall and application manager.
- Device manager and device/resource broker.
- Health, diagnostics, crash evidence and safe recovery.

Each service has a versioned protocol, explicit owner and capability policy, startup/readiness, resource limits, request deadlines, shutdown and teardown semantics, health state, bounded restart policy and crash-loop quarantine. A service restart is not proof that an in-flight operation succeeded.

IPC endpoint identity is bound to Boot Epoch, endpoint ID/generation, owner and service generation, with the authenticated client process identity and capability. Request identity is bound to that endpoint/client/service generation; responses must match the complete original request identity. Every message is untrusted input: version, structure, sizes, offsets, nested bounds, rights and buffer ownership are validated before use. Endpoint invalidation closes new admission before draining old requests; a restarted service receives a new generation and new endpoint binding. Full normative lifecycle, duplicate/replay, OUTCOME_UNKNOWN, safe-copy, shared-buffer and TOCTOU contracts live only in `TECHNICAL-SPECIFICATION.md` §4.4.1–§4.4.3.

### 3.3 Kernel authority

The privileged kernel remains the single source of truth for:
- CPU and interrupt/exception entry, privilege transitions and context switching.
- PMM, VMM, page tables, address-space primitives, mapping permissions and reclamation.
- Scheduler and minimal process/thread execution primitives.
- Syscall dispatch and validated/fault-recoverable user memory access.
- Capability and typed-object enforcement.
- Validated IPC and shared-memory mapping/revocation authority.
- Minimal device discovery, interrupt, DMA/IOMMU and hardware authority required by HAL.

PMM owns physical-page allocation/reservation/reference/lifetime; VMM owns virtual mappings, permissions, address-space isolation, replacement and teardown. These are separate contracts.

### 3.4 Driver/device branch

Driver path priority:
1. Native ProsenjitOS driver framework.
2. Isolated user-mode device services/drivers for suitable device classes.
3. Restricted framework-specific Windows/Linux driver compatibility research only after all prerequisites.

Foreign .sys and .ko binaries are never ordinary native kernel modules. No driver host receives unrestricted physical memory, raw kernel pointers, arbitrary MMIO/port access or unmediated DMA. Device broker owns identity, resource grants, IOMMU/bounce buffers, IRQ, reset, cancellation and quiescence. If safe teardown cannot be proven, quarantine the device and retain DMA-visible allocations.

Hardware coverage uses four layers: (1) native ProsenjitOS drivers; (2) standard protocol/class drivers such as USB HID/MSC, AHCI, NVMe and standard network/display paths; (3) narrowly scoped, isolated compatibility adapters; and (4) safe generic fallback or an explicitly unbound device. Selection prefers exact native match, native class match, exact admitted compatibility package, compatibility class adapter, safe fallback, then unbound diagnostic. Installer/bootstrap media must work offline and must never execute vendor installers just to obtain drivers. The goal is broad practical coverage and installation continuity, not a false promise of universal hardware support. Package inspection and hardware-ID matching are not driver execution or trust approval.

## 4. Native platform and filesystem architecture

### 4.1 Target ownership

The target architecture is a restartable user-space filesystem stack, consistent with the microkernel service model:

- **Kernel:** owns physical memory and virtual mappings, capability enforcement, block-device object authority, DMA/IOMMU and interrupt enforcement, and the minimal syscall/IPC/shared-memory primitives. It does not own pathname policy or the general VFS namespace.
- **Storage/Device Service:** owns device discovery policy, partition enumeration, block request scheduling and device lifecycle through kernel-granted block-device capabilities. Hardware drivers remain subject to the device broker and kernel/IOMMU enforcement.
- **VFS Service:** owns mount namespaces, path resolution, vnode/file-handle namespace, permission-policy orchestration, mount/provider lifecycle and guest-neutral filesystem operations.
- **ProsenjitFS Service/Provider:** owns the native ProsenjitFS format, allocation, journaling, metadata, recovery and native filesystem semantics behind the VFS provider protocol.
- **Compatibility providers:** FAT32/exFAT and future NTFS/EXT4 providers run behind the same bounded provider contract. A provider registry or linked library is not, by itself, process isolation.

ProsenjitFS remains the native filesystem format and first-class provider; “native” describes its format and integration, not a requirement that its implementation execute in ring 0. No user-space filesystem service receives raw kernel pointers, unrestricted physical addresses or direct unmediated DMA authority.

### 4.2 Transitional implementation boundary

The repository currently contains kernel-resident VFS/ProsenjitFS foundations. This is an implementation-stage fact, not the final ownership target. Preserve the working implementation while Phase 1 kernel/process/capability foundations and Phase 2 object lifetimes are stabilized. Move VFS and ProsenjitFS behind versioned user-space service/provider interfaces only under the Phase 3 migration gate in MASTER-PLAN.md and the normative contracts in TECHNICAL-SPECIFICATION.md. Do not create a second parallel VFS or filesystem implementation during migration.

### 4.3 Target storage flow

    Application / guest runtime
              |
       VFS client ABI / IPC
              |
       VFS Service (user space)
              |
       +------+-------------------------------+
       |                                      |
    ProsenjitFS                         Provider boundary
    Service/Provider                    FAT32 / exFAT / future NTFS, EXT4
       |                                      |
       +------------------+-------------------+
                          |
              Storage/Device Service
                          |
             Kernel block-device capabilities
                          |
           Kernel DMA / IOMMU / IRQ enforcement
                          |
            AHCI / NVMe / USB MSC / VirtIO
                          |
                       Hardware

VFS authorization and kernel-enforced capabilities are complementary: VFS applies namespace and filesystem policy; the kernel remains the final authority for object access, memory, device resources and DMA. Filesystem providers must not bypass file admission, quarantine or device permissions. Unsupported or malformed media must not be guessed, mounted or modified. Physical USB removable-media support is distinct from synthetic/QEMU provider tests.

### Native ProsenjitFS release intent

- **1.0:** native format/mount, bounded allocation/inodes, directory/file operations, VFS integration, journal/recovery, corruption/error tests and enforced permissions.
- **1.1:** mandatory authenticated encryption only after reviewed threat model, vetted AEAD, entropy/key provisioning, nonce uniqueness, key lifecycle and journal/recovery integration.
- **Later versions:** individually gated xattrs, ACLs, extent allocation, CoW/refcounts, snapshots, reflinks, sparse files, compression, quotas, parallel I/O, TRIM, resize, pooling and verified self-healing. These are not 1.0 claims or automatic commitments.

Checksums detect corruption; they do not reconstruct data. Automatic repair requires an independently verified redundant copy. Never guess or zero user data as a repair strategy.

## 5. Compatibility execution architecture

### 5.1 Native

Native ELF → native loader/linker → Native ABI → native services/syscalls → kernel-enforced resources.

No Linux/Windows translation on this path.

### 5.2 Linux/POSIX

Linux ELF → Linux startup adapter → Linux syscall/API translator → Linux semantic adapters → native services/kernel primitives.

Maintain Linux FD/file-description semantics, errno, signals, futex, clone/process, epoll/poll, mmap, sockets, paths and memory ordering as explicitly supported. Never treat guest syscall IDs as native syscall IDs.

### 5.3 Windows

PE32/PE32+ → PE image loader → DLL/API-set resolver → Win32/NT runtime → Windows semantic adapters → native services/kernel primitives.

Maintain Windows HANDLE types/access masks, NTSTATUS/LastError, UTF-16 paths, Registry hives/views, PEB/TEB, TLS, SEH/unwind, asynchronous I/O and Windows-visible object lifetimes as supported. Registry is a distinct virtual service, not merely a folder.

API behavior is classified as:
- Direct native mapping only when semantics are demonstrably equivalent.
- Native user-space service operation.
- Composite compatibility implementation.
- Deterministically unsupported.

System DLL names resolve to ProsenjitOS-owned compatibility modules/API-set contracts. Third-party/app-private DLLs require provenance, architecture, version, sandboxed search path and explicit support tier. No global host DLL replacement or search-order hijacking.

### 5.4 CPU architecture and binary translation

Same-ISA binaries with supported CPU features use the normal execution path; DBT is not required for x86-64 Windows/Linux binaries on an x86-64 host. Cross-ISA execution is an optional future backend with explicit guest CPU state, flags/SIMD, atomics/memory ordering, exception mapping, syscall routing, W^X-safe JIT, code-cache invalidation, feature gating, isolation and differential tests. ELF/PE parsing does not imply cross-ISA execution.

## 6. Graphics, audio, input, networking and desktop

There is one ProsenjitOS desktop/session. Native window/display services own windows and presentation. Guest APIs are frontends.

- **Graphics:** native backend boundary; Vulkan, OpenGL and Direct3D are separate API contracts. Optional Direct3D-to-Vulkan translation must report exact feature/API/GPU/backend combinations. Shader compilation/cache, GPU resource lifetime, fences, command validation, presentation, memory budgets, device loss/reset and software fallback are explicit.
- **Audio:** guest adapters over native audio service; endpoint/format negotiation, clock, buffers, latency, callbacks/events, hotplug and permissions.
- **Input:** HID, keyboard layout, pointer, focus, clipboard and game-controller semantics.
- **Media:** exact codecs/containers/profiles, licensing/provenance, sandboxing and hardware acceleration. Extension-based detection is not sufficient.
- **Networking:** native services with per-application capability policy and separate guest socket semantics.
- **Desktop:** adopt supported mature display/window components incrementally; do not create a parallel Windows shell or unnecessary new windowing system.

Fallback is explicit and observable. Software rendering is not equivalent to hardware acceleration; degraded capability must be reported.

## 7. Package and application lifecycle

One launcher/application manager handles native and supported guest applications. It owns bounded package detection, provenance/signatures/hashes, architecture/version, dependencies, per-app profiles, private libraries, permissions, install/update/uninstall transactions, journaling and rollback. EXE/MSI custom actions are untrusted code; no implicit elevation. Installation parsing does not imply installer execution compatibility.

## 8. Security, autonomous defense and recovery

Security is least privilege, isolation, explicit authority and safe recovery—not a promise of being impossible to compromise.

Application identity includes process/app/package identity, user, trust state, capabilities, sandbox profile, resource limits and audit context. Kernel enforcement remains authoritative.

Autonomous security pipeline:
1. Collect bounded process/file/memory/network/persistence telemetry and process-causality context.
2. Apply deterministic rules and policy.
3. Use AI analysis as an advisory/classification input when available.
4. Ask policy engine to allow, monitor, restrict, quarantine, block, isolate or revoke selected capabilities.
5. Kernel validates the principal, target and action and enforces the result.
6. Preserve privacy-safe evidence; recover only through verified filesystem/system recovery paths.

Unknown is not automatically safe or malicious. Low-risk unknown activity may be monitored; suspicious activity is restricted/quarantined; high-confidence critical activity can be contained without waiting for human approval. AI has no arbitrary kernel execution, memory-write, capability-grant or security-disable authority. If AI is unavailable, deterministic controls continue. False-positive control uses multiple signals, ancestry, behavior over time and resource sensitivity.

Recovery sequence is Detect → Verify → Repair → Verify → Rollback. Destructive repair is disabled by default. A checksum is not a source of replacement data; repair needs verified redundancy. Recovery must not overwrite the only known-good copy.

## 9. Health, diagnostics and observability

Health state is UNKNOWN, HEALTHY, DEGRADED, CRITICAL or FAILED; missing telemetry is UNKNOWN, never HEALTHY. Monitor CPU/scheduler, memory, storage, filesystem, kernel faults, devices, thermal/power and network only where real counters exist. Use counters, bounded snapshots and event-driven fault notifications. Telemetry must be bounded, rate-limited, privacy-safe and non-blocking in panic/interrupt contexts. Dropped events are counted. Persistent crash writes happen only in safe context; fatal exception paths must not enter VFS/block I/O.

## 10. Non-negotiable architecture rules

1. One OS/kernel authority.
2. Native/Linux/Windows ABIs remain separate.
3. Complex compatibility and services stay in user space where practical.
4. Kernel capabilities and security enforce every resource boundary.
5. No untrusted compatibility code or AI receives kernel authority.
6. Native drivers first; foreign drivers isolated and brokered.
7. No raw kernel pointers or physical addresses passed as user pointers.
8. No silent success stubs, unsupported API success or hidden fallback.
9. No service restart before revoking authority and quiescing resources.
10. No implementation claim without exact source/test evidence.
11. No big-bang microkernel rewrite; migrate service by service.
12. Third-party code requires license, provenance, security, portability and maintenance review.

## 11. Relationship to the implementation plan and accepted decisions

The accepted target decisions and their rationale are indexed in [docs/decisions/](decisions/README.md); ADR-0001 records the user-space VFS/ProsenjitFS target and UMDF-first driver compatibility priority. These records explain why the canonical architecture is shaped as it is; the three core documents remain authoritative for current requirements and sequencing.

This architecture does not authorize work by itself. The phase order and stop/go gates are exclusively in [MASTER-PLAN.md](MASTER-PLAN.md). Exact ABI, on-disk, lifecycle, error and test contracts are in [TECHNICAL-SPECIFICATION.md](TECHNICAL-SPECIFICATION.md). Current implementation status is always determined from current source, open PRs and exact-head workflows—not from this target diagram or an old status paragraph.


## 12. General AI service and natural-language administration

The OS AI API is a user-space service boundary, not a kernel subsystem. Applications and system tools call a policy-controlled API that may route to a local model, a user-managed LAN service or a remote provider. Provider choice, network access, credentials, quotas, data minimization and retention are controlled by OS policy. Applications never receive unrestricted provider credentials.

Natural-language administration is converted into a structured, inspectable action plan. AI-generated text or commands are data, not authority. Before execution, the OS identifies the user/session, classifies each action, checks capabilities and policy, and obtains explicit authorization for protected operations. A dry-run/preview is available for sensitive changes. Limited users cannot be silently elevated to administrative authority by an AI model.

AI availability is optional. Deterministic security, boot, permissions and recovery controls continue without AI. The AI service cannot execute arbitrary kernel code, alter kernel memory, grant capabilities, disable mandatory security, or directly mutate filesystem recovery state. The policy engine and kernel remain the enforcement authority.


## 13. Platform support and release profiles

ProsenjitOS is x86-64-first. Firmware producers, CPU/memory features, ACPI behavior and device drivers are independently versioned compatibility dimensions; a successful BIOS/QEMU boot is not evidence of UEFI, physical-device or suspend/resume support.

Maintain three explicit platform profiles:

- **Minimum profile:** the smallest documented x86-64 CPU feature set, memory floor, firmware path and storage/display/input devices that the release guarantees. Exact CPU flags and minimum RAM/storage values must be selected from tested implementation evidence, not guessed.
- **Reference profile:** named and revision-pinned systems used for continuous integration and release qualification, including at least one BIOS/legacy path and one UEFI/GPT path when both are advertised.
- **Extended profile:** additional CPU, RAM, NVMe/SATA, USB, Ethernet/Wi-Fi, Bluetooth, GPU, audio and power-management combinations admitted only after their own driver/provider tests.

The normative device-ID and evidence matrix belongs in TECHNICAL-SPECIFICATION.md §6.6. Each row records vendor/device/subsystem/revision IDs, firmware/ACPI version, driver/provider version, feature coverage, test level, known limitations and evidence. Unknown hardware remains unclaimed/unsupported; class-name recognition alone is not support.

The release sequence is: boot producer and memory contract → kernel/device authority → storage/input/display/network baseline → power lifecycle → optional AI/cloud adapters. Optional AI and cloud services must never be prerequisites for boot, local login, local files or baseline security. Secure Boot is not claimed until the complete signing, key-management, revocation, update and recovery chain is validated.
