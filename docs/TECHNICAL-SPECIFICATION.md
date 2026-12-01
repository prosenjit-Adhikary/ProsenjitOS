# ProsenjitOS — Technical Specification

**Normative companion to:** [ARCHITECTURE.md](ARCHITECTURE.md) and [MASTER-PLAN.md](MASTER-PLAN.md).  
**Scope:** cross-subsystem contracts, technical invariants and acceptance tests.  
**Status:** requirements and design contracts; not a claim that every implementation or test exists.  
**Change control:** changes to ABI, wire/on-disk format, security authority, ownership, phase dependencies or rollback semantics require reviewed migration and regression plans.

---

## 1. Global contract rules

Accepted architecture decisions are indexed in [docs/decisions/](decisions/README.md). ADR-0001 records the target ownership decision for VFS/ProsenjitFS and the UMDF-first driver compatibility priority. This specification contains the normative contracts and acceptance gates; an ADR does not override these requirements.

Every stable boundary defines:
- owner and authority; version, namespace and stable identifiers;
- fixed-width field types, alignment, endianness, structure size and reserved-field rules;
- caller identity, capability and access mask;
- pointer/buffer/string validation, bounds and resource budgets;
- ownership, lifetime, mutability, reference semantics and cleanup;
- concurrency, ordering, timeout, cancellation, backpressure and retry;
- deterministic errors and guest/native error translation;
- compatibility negotiation, deprecation and rollback policy;
- positive, negative, boundary, fault-injection and teardown tests.

Never optimistically reinterpret unknown ABI versions or structure layouts. Reject unsupported major versions, malformed sizes and unauthorized requests before state mutation. Unknown optional fields may be ignored only when explicitly reserved for forward-compatible extension. Never use a raw kernel pointer or physical address as a user-visible handle/pointer.

### Status vocabulary

Implementation status and compatibility tier are different:
- Implementation: Planned, In progress, Implemented, Tested, Verified, Deferred.
- Compatibility: Supported, Partial, Experimental, Unsupported.

Implemented means source exists. Tested names exact tests. Verified requires exact candidate commit and required gates. Parser/stub/compile-only/happy-path testing is not end-to-end support.

## 2. Boot, firmware and normalized handoff

### 2.1 Boot strategy

- Preferred long-term path: ProsenjitOS native BIOS/UEFI loaders producing one normalized ProsenjitOS Boot Protocol.
- Existing GRUB/Multiboot2 path remains optional compatibility/development adapter.
- Kernel does not depend on GRUB, MBR/GPT or a particular filesystem.
- MBR/GPT are partition/storage formats; partition discovery belongs below the bootloader/boot protocol boundary.
- Current native BIOS fixed-LBA prototype is an early boot path, not final disk installation format. Preserve it during migration.
- UEFI is a future producer: UEFI application, firmware boot services before ExitBootServices, final memory-map key handling and no boot-services calls after successful exit.

#### 2.1.1 Current native BIOS prototype boundary

The native BIOS bootstrap remains a deliberately fixed-layout loader prototype, not the final installer/storage layout:
- Stage 1 is exactly one 512-byte BIOS boot sector.
- Stage 1 loads a fixed 24-sector stage-2 area; the build derives kernel sector count and rejects overlap with reserved image regions and the ProsenjitFS test partition.
- Stage 2 collects BIOS E820 memory information and loads the flat kernel from the fixed bootstrap LBA layout. BIOS reads are bounded (at most 64 sectors / 32 KiB per request) through an E820-validated low-memory bounce buffer; protected-mode copies target the current validated kernel load range.
- The native BIOS path now emits Boot Protocol v1 from E820 input at physical 0x6000 and enters the kernel with the v1 magic/base contract below. It does not parse MBR/GPT or mount a filesystem; partition/filesystem discovery stays in the kernel storage stack.
- The native BIOS v1 producer currently requires a sorted, non-overlapping bounded E820 input and fails closed on ambiguous/unsupported layouts. The normative producer contract is reserved-wins normalization of unsorted/overlapping firmware descriptors. Do not claim arbitrary E820 normalization until the producer implements and tests that complete algorithm.
- Current PMM allocation/identity mapping is bounded to the established 1-GiB window. Higher RAM may be described by the handoff but is not thereby allocatable or mapped.
- GRUB/Multiboot2 remains a compatibility/development path. The full Multiboot2-to-v1 adapter is not established by the native BIOS v1 producer; keep legacy parsing as a distinct adapter and do not mix its magic/layout with v1.
- UEFI is a future producer with separate descriptor normalization and ExitBootServices/map-key acceptance tests.

The fixed-LBA bootstrap must remain independent of MBR/GPT, VFS, filesystem formats and storage drivers. MBR/GPT belongs to the storage layer; UEFI ESP/GPT installation logic belongs to UEFI tooling.

### 2.2 Boot Protocol v1 wire contract

The design baseline is a fixed-width little-endian x86-64 handoff. Entry: EAX = 0x31534F50, EBX = 32-bit physical base. The kernel preserves these before changing modes. The allocation base is repeated in self_phys and must equal EBX. Legacy GRUB Multiboot2 magic and current BIOS legacy native magic select separate adapter paths; neither may be misinterpreted as v1.

Header: exactly 128 bytes; header_size=128; total_size is the complete contiguous allocation, 128 bytes through 16 MiB; flags=0; self_phys is 8-byte aligned. All offsets are byte offsets from allocation base, not pointers.

| Offset | Field | Type | v1 rule |
|---:|---|---|---|
| 0 | magic | u32 | 0x31534F50 |
| 4 | version | u16 | 1 |
| 6 | header_size | u16 | 128 |
| 8 | total_size | u32 | 128..16 MiB |
| 12 | flags | u32 | zero |
| 16 | self_phys | u64 | equals EBX, 8-byte aligned |
| 24 | mmap_offset | u32 | nonzero, 8-byte aligned |
| 28 | mmap_count | u32 | nonzero |
| 32 | mmap_entry_size | u32 | exactly 24 |
| 36 | modules_offset | u32 | zero iff modules_count zero; otherwise 8-byte aligned |
| 40 | modules_count | u32 | bounded count |
| 44 | module_entry_size | u32 | zero iff no modules; otherwise exactly 24 |
| 48 | framebuffer_phys | u64 | zero only if absent |
| 56 | framebuffer_size | u64 | zero only if absent |
| 64 | framebuffer_width | u32 | pixels |
| 68 | framebuffer_height | u32 | pixels |
| 72 | framebuffer_pitch | u32 | bytes per scanline |
| 76 | framebuffer_format | u32 | 0 absent; 1 RGBX8888; 2 BGRX8888 |
| 80 | acpi_rsdp_phys | u64 | zero only if absent |
| 88 | acpi_rsdp_size | u32 | exact copied RSDP length |
| 92 | boot_device_offset | u32 | zero iff absent |
| 96 | boot_device_size | u32 | zero iff absent |
| 100 | boot_device_kind | u32 | 0 absent; 1 opaque ProsenjitOS device identity v1 |
| 104 | reserved | 24 bytes | all zero |

Memory-map record: 24 bytes, base:u64, length:u64, type:u32, attributes:u32. Type 1 is usable RAM; all other/unknown types are reserved; v1 attributes must be zero. Every range is nonempty and non-wrapping; normalized map is sorted and non-overlapping. Firmware inputs may overlap or be unsorted and must be normalized before v1 publication, with reserved/disabled/unknown winning. Gaps are unavailable. At least one usable record and one complete allocatable page below the current 1 GiB PMM limit must remain after reservations.

Module record: 24 bytes, start:u64, length:u64, type:u32, flags:u32. Type 1 initramfs, type 2 driver bundle. Flag bit 0 means optional; all other bits zero. Unknown mandatory type rejects; unknown optional type may be skipped only after full range validation.

Absence sentinels are exact:
- Framebuffer absent: all six framebuffer fields zero. Present records require nonzero base/size/width/height, supported format, pitch >= width*4, size >= pitch*height, checked arithmetic and physical-width validation.
- ACPI absent: address and size both zero. Present RSDP is an exact copied object, at least 20 bytes; revision 0 uses 20; revision 2+ uses declared length (at least 36), exact equality and both checksums. Revision 1 is unsupported.
- Modules absent: count/offset/entry size all zero. Present arrays use exact v1 record size.
- Boot device absent: offset/size/kind all zero. Present kind 1 has nonempty opaque payload; never expose BIOS drive number or firmware handle as identity.

All present in-allocation regions (header, mmap, modules, boot-device payload) must be wholly within total_size, non-overlapping, with checked multiply/add and alignment. The complete handoff allocation and all live RAM objects (kernel image, modules, RSDP copy, retained loader allocations) must be fully covered by reserved/non-usable map entries; adjacent reserved entries may cover one object, gaps or usable overlap reject. Cross-object aliases reject. Framebuffer MMIO is not required to be RAM-map-covered but must be within physical address width and disjoint from RAM objects.

Physical address width derives from CPU, not the handoff. Prefer CPUID.80000008H:EAX[7:0]; otherwise require PAE and use 36-bit fallback; reject width outside 32..52. Validate all half-open intervals with checked 64-bit addition: base below limit and exclusive end no greater than limit. Current early identity map/PMM is limited to 1 GiB: validate full memory map but admit only usable intersection below 1 GiB. Handoff and objects the early parser dereferences must fit below 1 GiB. Framebuffer pixels are not dereferenced by parser; map later before use.

### 2.3 Producer/adapter rules

- **E820:** validate returned ECX length before extension reads; 20-byte base is valid; 21–23 treated as base only; 24-byte extension validates ACPI 6.6 reserved bits; type 6 is disabled. Bounded 32-record collector must fail if continuation indicates more entries; never truncate.
- **Normalization:** split conflicting descriptors at boundaries and apply reserved-wins precedence; unknown types unavailable; no gap becomes usable.
- **GRUB/Multiboot2:** 8-byte aligned info base, 16 bytes..16 MiB, checked tag framing/alignment, exact final terminator; skip unknown tags only after generic validation. Mmap stride >=24 and multiple of 8; version 0; payload exact multiple. Validate modules and bounded UTF-8/NUL strings. Framebuffer duplicates reject; only exact 32-bpp RGBX/BGRX layouts map to v1; well-formed unsupported formats become absent. ACPI type 15 preferred, type 14 fallback; malformed preferred record rejects rather than downgrade; copy RSDP to reserved memory.
- **UEFI:** descriptor version/stride/array exactness; checked page arithmetic; runtime, ACPI reclaim/NVS, MMIO, persistent/unaccepted and unknown types remain reserved in v1; boot-services memory becomes usable only after successful ExitBootServices and all live objects carved out. Allocate required buffers before final GetMemoryMap; retry stale map key with bounded fresh-map sequence; no unrelated boot-service/protocol calls after first ExitBootServices attempt; none after success.

**Boot acceptance:** valid and malformed v1 handoffs; offset/count/size overflow; map normalization; every reserved object; aliases; framebuffer geometry; RSDP checksum/length; E820 short/extended records; Multiboot2 malformed tags/strides; UEFI descriptor/map-key/retry/post-exit rules; legacy BIOS and GRUB QEMU boots; fail before PMM on malformed mandatory data. Physical hardware and UEFI tests reported separately.

### 2.4 UEFI implementation and installer contract

UEFI is a distinct boot producer, not a BIOS code path with a different entry point. It must emit the exact Boot Protocol v1 normalized handoff and satisfy §2.3's descriptor, ownership and ExitBootServices rules.

- Implement an x86-64 PE/COFF EFI application with explicit firmware ABI, image/stack lifetime, protocol discovery and bounded allocation.
- Allocate and reserve every object needed after firmware exit before the final memory-map capture. Retry only stale map-key failures with a bounded GetMemoryMap/ExitBootServices sequence; after successful ExitBootServices, never call boot services.
- Preserve the final memory map, kernel/modules, copied ACPI data, framebuffer metadata and loader-owned objects in reserved ranges; do not assume boot-services memory is usable before successful exit.
- Installer tooling owns GPT/ESP discovery, partition creation/formatting, EFI boot-entry/fallback-path setup, upgrade, repair and rollback. The BIOS fixed-LBA bootstrap remains independent of GPT/ESP.
- Secure Boot signature verification, key enrollment/rotation/revocation, signed update and recovery policy are a later separately gated feature. A UEFI boot without Secure Boot does not qualify as Secure Boot support.

**UEFI acceptance:** OVMF/QEMU positive and malformed tests; stale map-key retry and bounded failure; descriptor stride/version/overflow; reserved-object coverage; no post-exit firmware calls; cold/warm boot; install/upgrade/repair/uninstall and fallback path. Release qualification additionally requires recorded physical UEFI systems. Secure Boot requires its own key lifecycle and recovery test campaign.

## 3. CPU, memory, scheduler and privilege contracts

### 3.1 PMM/VMM and address spaces

- PMM owns physical-page allocation, reservations, references and reclamation.
- VMM owns virtual mappings, permissions, address-space isolation, replacement and teardown.
- Kernel/user mappings remain distinct; canonical addresses, alignment, physical bounds, overflow and ownership are validated.
- W^X/NX enforced where supported; writable-executable mappings denied unless reviewed exception.
- Unmap invalidates stale translations; do not free pages referenced by another mapping or DMA pin.
- Shared pages are explicit, capability-controlled, permission-limited and revocable.
- Failed load/exit/partial map rolls back every acquired page and mapping.
- Per-process/service budgets prevent global exhaustion.
- SMP requires explicit TLB shootdown, per-CPU fault state, lock hierarchy and run-queue synchronization; single-CPU tests do not prove SMP.

#### 3.1.1 High-memory support beyond the early 1 GiB limit

The current early identity-map/PMM contract is explicitly limited to the usable physical-address intersection below 1 GiB (§2.2). This is a bootstrap limitation, not the final supported-memory ceiling. Do not advertise or expose RAM above that boundary as allocatable until the following work is complete:

- Replace the early-only identity-map assumption with a documented kernel mapping strategy (direct map, bounded mapping windows or another reviewed design) that can address every admitted physical frame without requiring all RAM to be permanently mapped.
- Use checked physical-width and page-index arithmetic throughout PMM, VMM, page-table construction, DMA pinning, memory accounting and diagnostics; preserve reserved, MMIO, firmware and unaccepted ranges.
- Ensure allocators can allocate, zero, map, unmap, reclaim and quarantine frames above 1 GiB; define address-space and direct-map limits from CPUID/platform evidence rather than constants copied from the early boot path.
- Test boundary-crossing allocations, sparse maps, fragmentation, page-table teardown, mapping failure rollback, exhaustion, DMA reachability constraints and physical-page ownership.
- Keep the boot handoff able to describe the complete memory map even when the current kernel can use only a subset. Never silently truncate the map.

**Status:** current early PMM/identity mapping is limited to 1 GiB. Full high-memory allocation/mapping is a future implementation milestone and is NOT VERIFIED by the boot-protocol parser or QEMU boot alone.

### 3.2 Process and thread lifecycle

Process states: NEW → READY → ZOMBIE → DEAD. A DEAD process never transitions back. Parent-child identity and direct-child wait are explicit. Exit retains status as ZOMBIE; wait/reap releases resources exactly once and unregisters only after references, address space and live/current/queued threads are gone.

Native spawn contract:
1. Validate version/flags, caller, argument/environment count and aggregate bytes, authorization and user buffers.
2. Resolve executable via VFS; retain stable file reference; require regular file.
3. Run executable admission/security policy before load.
4. Validate ELF class/machine/segments/alignment/entry/permissions; reject unsupported dynamic linking/relocations/TLS unless implemented.
5. Construct child as non-runnable.
6. Map validated segments and user stack; enforce user/kernel boundary and W^X.
7. Build initial ABI stack and first CPL3 interrupt frame. Never call user ELF entry as kernel C function.
8. Allocate owned kernel stack; scheduler/TSS RSP0 ownership validated.
9. Apply least-privilege capability/syscall policy and explicit handle inheritance.
10. Publish PID/process and enqueue thread only as final commit.

Failure before publication leaves no visible or runnable child. Roll back reverse dependency order: queue state, thread records/stacks, image pages/page tables, handles/references, VFS file reference/temp buffers, registry/parent linkage/process object. Any teardown that may fail requires complete read-only preflight before irreversible release or explicit retryable progress.

Wait/reap preflight includes stack slot/mapping/physical ownership, checked ranges, guard pages, TSS RSP0, current RSP exclusion, active CR3, handle entries/object refs and thread queue state. A rejected preflight leaves a retryable ZOMBIE with all resources and exit status intact. User copy-out failure must not silently reap.

Aggregate teardown/rollback preflight is one read-only transaction boundary and must complete before the first destructive mutation:
- Validate process-list and thread-registry chains as bounded, acyclic, unique lists; reject repeated nodes/cycles rather than looping or truncating.
- Validate the run queue and exact membership: a target thread is present exactly once when registered and absent when unpublished; head/tail and predecessor/successor links are consistent.
- Compare stack ownership against the entire thread registry, not only the target process. No two thread records may claim the same stack slot/base or any of the same physical stack pages, including aliases with another process or kernel thread. The current 64-slot stack arena provides a natural upper bound only after reconciling all registered thread types.
- Validate process-list membership exactly once, parent/child links, thread owner identity and final object-reference accounting (including the child's own self-handles and no unexpected external references).
- Run complete thread-stack, handle-table and address-space destruction preflights, including active CR3 and current RSP/TSS RSP0 exclusion, before closing handles or freeing pages.
- After aggregate preflight succeeds, perform the deterministic teardown sequence under the current single-CPU interrupt-exclusion model. If a lower-level release can still fail after preflight, introduce explicit retryable progress state; never leave a partially destroyed ZOMBIE or DEAD object visible.

Corruption-injection tests must violate each preflight invariant independently and snapshot/compare process/thread state, registry/run-queue links, object references, handles, page tables, PTEs, stack-slot bitmap and physical allocation state. Rejection must leave every snapshot unchanged; after restoring the fixture, retry must complete exactly once. This does not imply SMP safety.

**Historical source-audit warning:** existing process_create() was documented not to load ELF/create a runnable thread; init ELF loading was a special boot path, not general spawn. Existing scheduler frame/TSS and wait/reap ordering constraints must be revalidated against current source before implementation. Do not assume this audit is current status.


#### 3.2.1 Process identity, atomic publication and rollback invariants

The following are normative design contracts. They describe required behavior; they do not assert that the current source implements or passes these rules.

**INV-PROC-ATOMIC-CREATE — transactional process publication**

- Process creation is one transaction spanning the process object/PCB, authoritative identity reservation, address-space root and page tables, kernel and user stacks, initial thread/context, capability table, IPC endpoint, executable mappings, runtime initialization and all registry/parent/run-queue links.
- The process remains unpublished and non-runnable while resources are allocated and initialized. Registry entries may be staged internally, but no external lookup, IPC admission, parent-visible handle or scheduler path may treat the process as committed.
- The commit point is one authoritative kernel publication operation. Process lookup, capability lookup, IPC admission and scheduler eligibility must agree on the same committed identity/generation and memory-ordering boundary. READY means committed and eligible to run; RUNNING means actually selected by the scheduler.
- Reserve PID plus its next generation and a unique process-instance identity before construction. Do not expose the reservation as a live process.
- Any pre-commit failure enters rollback. A partially initialized process must never become runnable or externally visible. Publication interrupted before its commit point is failure, not partial success.
- Kernel stacks belong to the trusted kernel address space; user stacks belong to the process address space. Their mappings, references and teardown paths must not be conflated.

**INV-PROC-ROLLBACK-COMPLETE — dependency-safe, idempotent rollback**

- Rollback first closes new admission and publication, then removes staged registry visibility, revokes partial capabilities, closes/unregisters IPC endpoints, stops the initial thread, releases ordinary mappings/references in dependency-safe order, and destroys identity/process metadata last.
- Reverse initialization order is a useful default, but references, CPU/TLB use, service leases and device DMA may outlive the allocation step. Physical release must follow lifetime evidence, not merely reverse allocation order.
- Rollback is idempotent. Repeated rollback cannot double-revoke, double-free, double-decrement accounting, or release a resource still referenced by a CPU, service or device.
- Explicit outcomes: ROLLED_BACK (all resources safely released); ROLLED_BACK_WITH_QUARANTINE (logical rollback complete but one or more physical resources retained safely); ROLLBACK_PENDING (retryable cleanup remains); ROLLBACK_INCONSISTENT (ownership/accounting mismatch requiring critical diagnostics).
- A failure after partial cleanup must retain enough progress/ownership metadata for safe retry. Never mark the process DEAD or free its identity metadata while cleanup still needs that metadata.

**INV-CAP-UNFORGEABLE — kernel-authoritative capability**

- A user-visible handle, integer, slot number, pointer or bit pattern is only an opaque lookup reference; it is never authority by itself. Every operation resolves through the authoritative kernel capability/object table.
- The authoritative record binds holder process identity and generation, capability slot and generation, target object identity and generation, granted rights, revocation state, lineage/policy and in-flight reference/lease accounting.
- Authorization requires requested rights to be a subset of granted rights. A request containing any ungranted right is rejected; silently intersecting or dropping excess rights is not an authorization success.
- Cross-process transfer is explicit: GRANT creates recipient authority while the sender retains its authority; MOVE transfers authority and revokes the sender's authority at the atomic commit; DERIVE creates a child capability with a strict subset of parent rights.
- Transfer validates source authority, recipient identity and policy, target object generation, requested rights and capacity before commit. Pre-commit failure leaves the sender unchanged and removes any staged recipient slot. A committed MOVE has exactly one active owner; an uncommitted MOVE leaves the sender as owner.

**INV-CAP-GEN-STALE — generation-bound references**

- Every capability operation validates all applicable authoritative generations: boot epoch, process instance/generation, capability slot generation, object generation, and service/device generation when the object is service- or device-owned.
- Reuse of a PID, slot, object ID or endpoint ID must not make an old reference valid for a new object. Generation mismatch returns a deterministic stale/invalid result.
- Generation counters are monotonic within their defined scope. They must never silently wrap or reset to zero. Before exhaustion, retire the affected identity/slot and do not reuse it unless a new, independently validated identity domain makes old references impossible to accept.
- A boot-scoped identity must include the boot epoch; a per-PID generation alone is not a complete cross-boot identity.

**INV-CAP-REVOCATION — explicit lineage and revocation barrier**

- Capability derivation records parent/child lineage. Revocation policy is explicit:
  - CASCADE: revoking a parent revokes all descendants.
  - INDEPENDENT: a child survives parent revocation only where policy explicitly authorized independent authority at derivation time.
  - SCOPE_BOUND: all capabilities bound to the selected service, device, session or other authority scope are revoked together.
- Default DERIVE policy is CASCADE. Independent authority is opt-in and must not arise accidentally from copying a handle.
- Revocation states are ACTIVE → REVOKING → REVOKED → RECLAIMABLE. At REVOKING, new operation admission closes. Already-admitted operations retain explicit in-flight references and must complete, safely abort, or report an uncertain outcome according to their operation contract. REVOKED does not mean the underlying object or physical resource has been freed.
- Service restart uses a generation barrier. For example, Service Generation 12 is closed to new admissions before Generation 13 is published. Old generation capabilities/endpoints remain invalid; in-flight work is drained or settled before old state is reclaimed. Never redirect an old request silently to the new generation.
- Concurrent lookup and revoke have one defined linearization point. A lookup either obtains a valid pinned reference before the barrier or is rejected after it; it must never observe freed storage.

**INV-PROC-EXIT-REVOKE — process-wide EXITING barrier**

- EXITING is the process-wide linearization point that closes admission of new syscalls requiring process authority, IPC sends/receives, capability grants/transfers, endpoint publication and new service/device leases. All threads must observe the same process generation/state transition.
- Existing operations are inventoried and drained, cancelled or settled under their contracts. Services must reject new work from the exiting process generation. An operation whose commit status cannot be proven returns OUTCOME_UNKNOWN rather than fabricated success or failure.
- Transfer semantics are commit-sensitive: a MOVE committed before EXITING remains owned by its recipient according to recipient policy; a MOVE not committed before EXITING is aborted and sender authority is revoked as part of process teardown. A GRANT or DERIVE already committed is handled by its recorded lineage/policy; staged, uncommitted recipient authority is removed.
- Process exit/crash revokes the process's capabilities, endpoints, registrations and leases. It does not automatically free physical memory still pinned by a service, CPU mapping or device.
- Guest-specific errors such as Linux EBADF/ESTALE/EPIPE or Windows invalid-handle/NTSTATUS values are produced only by their respective ABI adapters. Shared native services use native status values.

**INV-PROC-GENERATION — PID reuse and boot-scoped identity**

The authoritative process identity is the tuple (Boot Epoch, PID, Process Generation, Process Instance ID). PID is a reusable namespace value, not a globally unique process identity.

- Process Instance ID is monotonically allocated and unique within one boot epoch. Process Generation is maintained per PID and advances before that PID is reused. All registries, capabilities, IPC endpoints, wait/parent references and service leases bind to the complete applicable identity, not PID alone.
- Boot Epoch must not silently return to an earlier value after reboot. Use a persistent monotonic epoch with crash-safe update/validation (for example, redundant versioned records with integrity checks and an atomic commit marker). If persistent epoch integrity cannot be established, do not accept prior-boot identities as current; enter a fail-closed identity-recovery path rather than resetting the epoch to a reusable value.
- A PID may be reused after the previous instance has reached DEAD or a fully rolled-back logical state, all old identity/authority lookups have been invalidated, and the per-PID generation has advanced. Physical pages retained in DEFERRED or QUARANTINED state do not by themselves prevent PID reuse, provided no old process identity or authority can resolve to the new instance.
- Neither Process Generation nor Process Instance ID may silently wrap or reset to zero. Retire a PID slot/identity domain before exhaustion. A new boot epoch separates boot domains but does not excuse accepting stale references.
- Old process references must fail even if the PID is reused immediately after identity invalidation.

**INV-PROC-DEFERRED-FREE — logical exit is distinct from physical reclamation**

Process exit ends logical ownership and authority, but physical resource reclamation waits until every relevant CPU, mapping, service and device reference is safely gone.

- Resource lifecycle: OWNED → RELEASE_REQUESTED → DEFERRED → QUIESCING → REVOKING_DMA (DMA-backed resources only) → VERIFYING → SAFE_TO_UNPIN → FREED. A resource that cannot be proven safe transitions to QUARANTINED; it cannot return to the allocator by timeout or optimistic assumption.
- SAFE_TO_UNPIN requires all applicable conditions: no live owner or new lease admission; all CPU/service references drained; mappings revoked; required TLB shootdowns acknowledged by every affected CPU; asynchronous operations settled; and, for DMA-backed memory, device DMA quiescence established, interrupt/completion activity synchronized, IOMMU mappings and IOTLB state revoked/verified, and device/resource generation invalidated as required.
- Ordinary private pages with no external lease or DMA may be released once CPU references, mappings, TLB state and ownership accounting are verified. Do not impose irrelevant IOMMU work on non-DMA pages.
- Shared/service-backed pages remain pinned until every lease/reference is released. DMA buffers remain pinned until DMA stop/quiescence and IOMMU revocation are independently established. IOMMU unmap alone is not proof that in-flight DMA has stopped.
- QUARANTINED pages are excluded from all allocator free lists and cannot be mapped or assigned to another process/service. Recovery may retry quiescence, device reset and IOMMU verification; release occurs only after the complete safety predicate passes. If safety cannot be proven, retain the resource and report the leak/quarantine rather than risk reuse.
- Deferred-free accounting is authoritative and idempotent: each resource has stable identity/generation, owner, pin/lease references, release state, reason, retry/recovery state and evidence links. Duplicate release requests cannot decrement references twice.
- Evidence: E4 runtime snapshots/lease ledger/allocator state are required for implementation verification. DMA/IOMMU hardware claims require E5 hardware evidence; emulator-only evidence is not a physical isolation proof.

Required Batch B adversarial tests:
- Process creation failpoints at every allocation/initialization stage; interrupted commit; concurrent lookup during commit; rollback repeated and on multiple CPUs; registry/run-queue/allocator snapshots unchanged on rejected preflight.
- Capability guessed/forged slot, wrong object type/generation, extra rights, unauthorized GRANT, excessive DERIVE, MOVE before/after commit, duplicate revoke, parent CASCADE, explicit INDEPENDENT child, SCOPE_BOUND group revoke, revoke-vs-lookup race and outstanding references.
- EXITING concurrent with IPC admission, capability transfer and service lease creation; process crash during MOVE; stale handle after PID reuse; duplicate exit and repeated teardown.
- PID reuse after crash, old Process Instance ID lookup, persistent Boot Epoch corruption/torn update, generation retirement boundary and no-wrap/no-zero-reset behavior.
- Exit during active shared-memory/DMA lease, duplicate release, IOMMU invalidation failure, device reset/reverification, quarantine reuse attempt, stale TLB/reference and delayed service completion.

Verification status: all eight Batch B invariant designs are DESIGN FINALIZED for planning purposes. Their implementation status remains NOT_VERIFIED until source inspection and the required tests/evidence pass. DESIGN FINALIZED, IMPLEMENTATION VERIFIED and PHASE/GATE PASSED are separate states.


#### 3.2.2 Batch B verification catalogue and evidence binding

The following IDs are stable test identifiers. Implementations may split a test into subtests, but must preserve the parent ID and record the exact subtest/build/evidence mapping. A test name in this specification is a requirement, not evidence that the test has run.

**Process creation and rollback**

| Test ID | Required scenario | Required assertion |
|---|---|---|
| PROC-001 | PCB/process-object allocation failure | No published process; all prior reservations safely rolled back. |
| PROC-002 | Address-space root or page-table allocation failure | No leaked mapping/table; no runnable process. |
| PROC-003 | Kernel-stack allocation failure | Kernel-stack ownership/accounting unchanged; no partial publication. |
| PROC-004 | User-stack allocation or mapping failure | User address space rolled back without releasing unrelated kernel resources. |
| PROC-005 | Initial thread/context construction failure | No scheduler-visible thread; process remains unpublished. |
| PROC-006 | Capability-table allocation/initialization failure | Partial capability slots revoked; no authority escapes. |
| PROC-007 | IPC endpoint allocation/binding failure | Endpoint unregistered; no externally reachable half-created process. |
| PROC-008 | Executable mapping violates W^X/NX contract | Commit rejected; no writable-executable alias or runnable process. |
| PROC-009 | Interrupt/failure immediately before or during process commit | Exactly one outcome: fully committed or fully rolled back; never partial visibility. |
| PROC-010 | Concurrent process/capability/IPC lookup during commit | Lookup observes either not-published or fully committed identity. |
| PROC-011 | Rollback while multiple CPUs hold transient references | No premature page-table/stack/object reclamation; all required CPU acknowledgements observed. |
| PROC-012 | Rollback while a service/DMA lease is active | Logical process teardown completes, but leased memory remains pinned/deferred or quarantined. |
| PROC-013 | Duplicate/concurrent rollback request | Idempotent result; no double free, double revoke or accounting underflow. |
| PROC-014 | Cleanup service interruption during rollback | State remains retryable and ownership metadata survives; no unsafe reclamation. |
| PROC-015 | Allocator/ownership accounting mismatch | ROLLBACK_INCONSISTENT and critical diagnostic; do not guess or free. |
| PROC-016 | Process crash during capability MOVE | Atomic commit boundary decides the result; no two active owners and no lost authority. |
| PROC-017 | Process exit during IPC send/receive or waiter registration | EXITING closes new admission; admitted work drains/aborts/returns OUTCOME_UNKNOWN as specified. |
| PROC-018 | Duplicate or concurrent process exit | Teardown is idempotent and finalization occurs once. |
| PROC-019 | Old process handle/reference after PID reuse | Old generation/instance reference is rejected. |
| PROC-020 | Capability/lease admission racing with EXITING | No new authority or lease is admitted after the EXITING linearization point. |

**Capability authority, generations and revocation**

| Test ID | Required scenario | Required assertion |
|---|---|---|
| CAP-001 | Guess a valid-looking handle/object number | Guessing alone grants no authority; kernel lookup rejects absent capability. |
| CAP-002 | Forge slot/generation or reuse a retired slot | Authoritative slot generation and owner validation reject the forged/stale reference. |
| CAP-003 | Request rights beyond the granted set | Entire request is rejected; no silent rights intersection. |
| CAP-004 | Unauthorized GRANT to another process | Recipient receives no capability; sender remains unchanged. |
| CAP-005 | DERIVE with rights exceeding parent rights | Derivation rejected; no child capability published. |
| CAP-006 | MOVE before and after its commit point | Before commit sender retains authority; after commit recipient alone owns the moved authority. |
| CAP-007 | Reuse capability slot while an old reference exists | Old slot generation cannot resolve to the new capability. |
| CAP-008 | Service restart with stale service generation | Old capability is rejected after the generation barrier. |
| CAP-009 | Process restart/PID reuse with stale process generation | Old process capability is rejected. |
| CAP-010 | Generation retirement boundary / maximum counter value | No wrap, zero reset or unsafe reuse; identity domain is retired. |
| CAP-011 | Object-type confusion | Capability for one object type cannot authorize an operation on another type. |
| CAP-012 | Duplicate/repeated revocation | Revocation is idempotent; no double release or reference underflow. |
| CAP-013 | Revoke while an operation is in flight | Admission closes at the linearization point; prior operation settles under its contract. |
| CAP-014 | Attempt slot/object reuse before references drain | Reuse is rejected until the object is RECLAIMABLE. |
| CAP-015 | Revocation races with MOVE commit | Exactly one atomic outcome is recorded; sender/recipient authority is never ambiguous. |
| CAP-016 | Revoke parent with CASCADE descendants | All descendants are invalidated; none can create new operations. |
| CAP-017 | SCOPE_BOUND group revoke racing with lookup | Scope admission closes first; all old-scope references are rejected after the barrier. |
| CAP-018 | INDEPENDENT child after parent revoke | Child survives only if independent authority was explicitly authorized and recorded at derivation. |

**Process identity and deferred physical reclamation**

| Test ID | Required scenario | Required assertion |
|---|---|---|
| GEN-001 | Reuse PID after clean exit | Per-PID generation advances; old process instance lookup fails. |
| GEN-002 | Reuse PID after crash with old service/IPC references | Identity invalidation prevents old references resolving to the new process. |
| GEN-003 | Persistent Boot Epoch record torn, corrupt or unavailable | Fail-closed recovery; never reset to an epoch that can validate stale identities. |
| GEN-004 | Process Generation or Process Instance ID at retirement threshold | Identity is retired before wrap; no zero reuse. |
| GEN-005 | Reboot followed by replay of a prior-boot reference | Boot Epoch mismatch rejects the stale identity. |
| DF-001 | Private page with no external lease or DMA | Free only after CPU references, mappings and required TLB acknowledgements are complete. |
| DF-002 | Shared page with an outstanding service lease | Page remains pinned/deferred until the final valid lease is released. |
| DF-003 | Process crash while a device is actively DMA-reading/writing a buffer | Buffer is not unpinned until DMA quiescence and IOMMU revocation are verified. |
| DF-004 | IOMMU unmap/invalidation failure | Resource enters QUARANTINED; allocator reuse is forbidden. |
| DF-005 | Device DMA stop/quiescence cannot be established | Resource remains QUARANTINED/PIN_PENDING; timeout is not proof of safety. |
| DF-006 | Attempt to allocate a quarantined physical frame | Allocator rejects the frame; no process/service mapping is created. |
| DF-007 | Duplicate or concurrent release/unpin request | Reference and lease accounting changes at most once per release token. |
| DF-008 | Stale CPU mapping/TLB/reference during reclamation | Physical frame remains retained until all relevant CPU acknowledgements and references are complete. |
| DF-009 | Delayed service completion after process exit | Completion cannot revive the old process identity or release a resource still in use. |
| DF-010 | Device reset followed by IOMMU and ownership re-verification | Release occurs only after the complete SAFE_TO_UNPIN predicate passes. |

**Evidence binding by invariant**

| Invariant | Minimum evidence for a component-level PASS | Implementation verification target | Hardware-specific condition |
|---|---|---|---|
| INV-PROC-ATOMIC-CREATE | E3 | E4 publication/lookup/scheduler snapshots | Not normally E5 |
| INV-PROC-ROLLBACK-COMPLETE | E3 | E4 allocator/object/capability accounting and failpoint traces | E5 when DMA resources are involved |
| INV-CAP-UNFORGEABLE | E3 | E4 authoritative lookup/rights/transfer traces | Not normally E5 |
| INV-CAP-GEN-STALE | E3 | E4 generation table and stale-reference rejection traces | Persistent boot storage must be tested on the target platform where claimed |
| INV-CAP-REVOCATION | E3 | E4 barrier, lineage, in-flight reference and revoke-race traces | E5 for device/IOMMU-backed authority |
| INV-PROC-EXIT-REVOKE | E3 | E4 process-wide admission/drain/transfer traces | E5 when exit involves DMA/device leases |
| INV-PROC-GENERATION | E3 | E4 PID/instance/epoch persistence and reuse traces | Target persistent-storage behavior must be verified for cross-reboot claims |
| INV-PROC-DEFERRED-FREE | E4 | E4 pin/lease ledger, allocator exclusion and quiescence snapshots | E5 for physical DMA/IOMMU isolation and invalidation claims |

E1 source/static inspection and E2 unit assertions are useful prerequisites but cannot alone establish a PASS for the above runtime invariants. E3 means component integration with observable cross-component state; E4 means runtime state/permission/revocation evidence; E5 means target-hardware evidence. Emulator-only evidence cannot satisfy a physical IOMMU/DMA requirement. Missing mandatory evidence yields INCONCLUSIVE, not PASS.


### 3.3 Interrupt and scheduler

- Define exact saved-frame ABI for CPL0/CPL3, including user RSP/SS tail and selector/RFLAGS validation.
- Per-thread owned kernel stack; TSS RSP0 points to selected thread stack; IST stacks have explicit per-CPU ownership and guards.
- Failed address-space switch restores prior stack/TSS state.
- Do not enable CPL3 timer preemption before complete frame lifetime and scheduler return path is verified.
- Idle-thread/no-successor behavior must be explicit; no unsafe reuse of blocked thread frames.
- Lock ordering and interrupt disabling rules are documented; single-CPU foundation is not SMP-safe by implication.

## 4. Syscall, usercopy, objects and IPC

### 4.1 Syscall ABI

Each ABI has its own syscall namespace and register/argument convention. Native ABI version is explicit. Validate syscall number, widths, pointers, lengths, structures, reserved bits and caller capabilities. Unknown calls return deterministic unsupported errors. Do not reuse syscall numbers or map Linux/Windows syscall IDs directly to native IDs.

### 4.2 User memory access

Validate full ranges and permissions before access; checked arithmetic; no user pointers retained after syscall without pin/reference contract. Fault-recoverable copy must have per-CPU fault state before SMP. IPC queue locks must not be held while copying user memory. Concurrent unmap and page-fault behavior must be explicit.

### 4.3 Typed objects and guest adapters

Native objects have typed identity, generation, references and access policy. Windows HANDLE table and Linux FD/file-description table are distinct per-process adapters:
- Windows: opaque values, object type, granted access, inheritability, duplicate/close/wait and invalid-handle semantics.
- Linux: integer descriptors, descriptor flags, close-on-exec, dup family and file-description sharing.
- Both map to validated native references; no guessed numeric equality; every operation rechecks access.


> **Source-PR preservation note — PR #654:** This section preserves the native object-lifetime source audit and its proposed invariants: stable handle lookup that pins a reference, reference-count/finalizer ownership, close-versus-lookup safety, duplicate/transfer rules, IPC waiter lifetime, and the distinction between VFS operation serialization and actual vnode/open-file storage lifetime. The dated source-audit baseline and its limitations are retained below; re-audit current source before claiming implementation.

#### 4.3.1 Native object lifetime and stable handle acquisition

The native object layer is the shared lifetime foundation; guest HANDLE and FD tables are adapters, not independent object managers.

- Every object has a stable type, generation/identity, access policy, reference ownership and a defined finalization/destruction path. A reference count reaching zero invokes the type-specific finalizer exactly once; destruction must not race an operation holding a live reference.
- Handle lookup is an acquire operation, not merely a table-slot validation. Under the table's synchronization boundary, validate slot state, generation, object type and granted rights, then acquire a stable object reference before releasing that boundary. The caller holds that reference for the complete operation and releases it on every success and failure path.
- Close removes or invalidates the handle entry exactly once and drops the handle-owned reference only after the table mutation is committed. A concurrent lookup either obtains a valid pinned reference or receives a deterministic stale/closed-handle error; it must never observe freed object storage.
- Duplicate and transfer create new references only after validating source rights, target policy and reference-count capacity. Cross-process transfer attenuates rights explicitly; native pointers, object addresses and raw capability-table entries are never exposed to guests.
- Object/table synchronization must match the actual execution model. The current single-CPU interrupt-exclusion pattern is not an SMP lock. Before enabling SMP, use a documented lock/atomic-reference design with lock ordering, memory ordering, per-CPU rules and race tests.
- The VFS file-operation busy gate serializes operations on a live file handle; it is not a storage-lifetime reference count. Preserve mount pins, vnode references and provider active-operation accounting. A future shared native file object owns the VFS open-file lifetime and closes it exactly once after the last stable reference is released.
- IPC waiters, pending operations and cancellation paths hold explicit references for as long as they can access the channel/object. Peer death, timeout, cancellation and close must unregister waiters before releasing the final object reference.

Required tests: stale generation, invalid/type-confused handle, rights escalation, duplicate/transfer, double close, close-versus-lookup, reference overflow/underflow, finalizer exactly once, cross-process isolation, table exhaustion, peer death/waiter cancellation, VFS close/unmount ordering and leak-free process teardown. Single-CPU tests do not establish SMP safety.

**Source-audit baseline (main `495291ecf1f2eda34d507e1c8ed09af641e9bb86`, 2026-11-28/29):** the audit recorded ordinary non-atomic native reference counters without a type-specific finalizer, handle lookup that did not pin a stable object reference across the caller's operation, and a VFS operation gate that was not an object-storage reference. PRs #642 and #651 were open, overlapping proposals and were not integrated into main at that baseline. Re-fetch current source and reconcile those PRs before treating any of these findings as current implementation status. This is a source-audit record, not a claim that the proposed lifetime API already exists.

### 4.4 IPC and shared memory

Copy IPC is correctness baseline. Protocol includes endpoint owner/identity, capability transfer/attenuation, fixed message bounds, ordering, queue limits, fairness, blocking/wakeup, timeout, cancel, backpressure, sender/receiver death, close and revocation. Shared memory defines mapping rights/direction, ownership, lifetime, synchronization, page alignment, alias/overflow checks, revoke and process death. DMA memory is a separate device API, not ordinary shared memory.

Acceptance: oversized/malformed, unauthorized transfer, stale endpoint, timeout/cancel, queue full, peer death, close races, shared mapping rights, revocation, aliasing and leak tests. Measure zero-copy before performance claims.


#### 4.4.1 C-01 — INV-IPC-ENDPOINT-IDENTITY

An IPC endpoint is a kernel-mediated authority bridge, not a guessable channel number. Its authoritative identity is (Boot Epoch, Endpoint ID, Endpoint Generation, Owner/Service ID, Service Generation). Every connection also binds the authenticated client Process Instance ID and Process Generation, plus the capability/rights under which the connection was established.

- User space cannot connect to or address an endpoint by a raw guessed number alone. Every open, send, receive, transfer, close and administrative operation resolves through the authoritative kernel endpoint table and validates the caller's capability, endpoint generation, owner and service generation.
- Endpoint creation is transactional: ALLOCATING → AUTHENTICATING → staged owner/capability/service binding → atomic publication → ACTIVE. No partially authenticated or partially registered endpoint is externally visible or accepts traffic.
- Endpoint lifecycle is ACTIVE → INVALIDATED → DRAINING → RETIRED. INVALIDATED closes new request admission immediately. DRAINING settles or safely aborts already-admitted requests and leases. RETIRED endpoint identity is never silently revived.
- Service restart is a generation barrier. When Service Generation N is invalidated, every endpoint bound to N stops accepting new traffic before Generation N+1 is published. The new service instance creates or negotiates a new endpoint with a fresh endpoint/service generation binding. Old endpoints are never redirected to the new instance.
- Endpoint ID reuse requires a generation advance and complete invalidation of old references. If generation cannot safely advance, retire the ID. Boot Epoch prevents cross-boot aliasing and follows the persistent boot-identity contract in INV-PROC-GENERATION.
- A send racing service crash is linearized at request admission. Before admission, reject with native endpoint/service-invalid status. After admission, the operation must be drained, cancelled or reported OUTCOME_UNKNOWN if commit cannot be established. Never infer operation success from endpoint restart.
- Endpoint invalidation is idempotent. A duplicate close/revoke cannot double-release waiters, capabilities or endpoint references.

Required tests: IPC-EP-001 guessed/raw endpoint; IPC-EP-002 forged or insufficient capability; IPC-EP-003 stale service generation (for example 12 → 13); IPC-EP-004 endpoint ID reuse with stale reference; IPC-EP-005 crash during endpoint publication; IPC-EP-006 concurrent crash and send; IPC-EP-007 old endpoint after restart; IPC-EP-008 duplicate invalidation; IPC-EP-009 attempted old-generation rebuild; IPC-EP-010 unauthorized client. Minimum integration/fault-injection evidence E3; target runtime endpoint-table, generation and race-trace evidence E4.

#### 4.4.2 C-02 — INV-IPC-REQUEST-IDENTITY

Every admitted IPC operation has one immutable, generation-bound request identity. A request ID is correlation and replay-control metadata, not authority.

- Request identity binds Boot Epoch, client Process Instance ID and Process Generation, endpoint ID and Endpoint Generation, Service ID and Service Generation, and Request ID. The kernel/IPC authority assigns or validates the request ID within this identity domain; a client-chosen integer alone is never trusted as globally unique.
- Request IDs must not be reused while an earlier request, response, cancellation, waiter, replay record or outcome record can still refer to them. Use a monotonic per-client/endpoint sequence or an equivalently collision-safe allocator, with explicit exhaustion/retirement behavior and no silent wrap. Boot and generation fields prevent cross-instance confusion.
- Responses must match the complete original request identity and authenticated peer/endpoint generation. A late response from an old service generation, a different client generation, or a reused request number is rejected and cannot complete a new request.
- Request lifecycle is CREATED → SUBMITTED → ACCEPTED → RUNNING → COMPLETED, FAILED, CANCELLED or OUTCOME_UNKNOWN. ACCEPTED is not completion. Cancellation acknowledgement is distinct from operation completion; a cancellation race cannot turn an already-committed operation into a claimed cancellation.
- Duplicate detection is scoped to the complete request identity. An exact duplicate with the same request identity and same validated operation/payload may attach to the existing in-flight result or receive its recorded terminal result where replay is permitted. Reuse of the same identity with a different opcode, target, rights or payload digest is a protocol violation and is rejected.
- Mutating/non-idempotent operations must not be automatically retried after timeout, peer death or service restart unless a durable transaction/idempotency record proves whether the original operation committed and safely deduplicates replay. If commit cannot be determined, return OUTCOME_UNKNOWN. Read-only/idempotent operations may retry only when their semantics explicitly permit it.
- Request records hold references to the endpoint, client identity, buffers and relevant objects until completion/cancellation/outcome settlement. Client death does not permit premature release of resources still used by a service/device. Recovery must account for pending requests before retiring old generation state.
- Durable operations that promise duplicate suppression across service or system restart require durable replay/transaction records. A volatile request table cannot prove exactly-once behavior across power loss; do not claim exactly-once semantics without durable commit evidence.

Required tests (stable IDs): IPC-REQ-001 identical duplicate attaches to the same in-flight/result record; IPC-REQ-002 same request identity with altered opcode/payload/rights is rejected; IPC-REQ-003 late response after service restart is rejected; IPC-REQ-004 stale client generation is rejected; IPC-REQ-005 request sequence exhaustion/retirement does not wrap; IPC-REQ-006 response from wrong endpoint/service generation is rejected; IPC-REQ-007 timeout after a possible commit returns OUTCOME_UNKNOWN unless durable evidence resolves it; IPC-REQ-008 crash before commit versus after commit is distinguished; IPC-REQ-009 duplicate cancellation is idempotent and does not claim operation completion; IPC-REQ-010 client death with in-flight buffer/service references does not cause premature release; IPC-REQ-011 replay after restart is deduplicated only with a durable outcome record; IPC-REQ-012 same request ID under a different boot/client/endpoint identity is not the same request. Minimum E3; target E4 runtime request-state, response-correlation and replay evidence.

#### 4.4.3 C-03 — INV-IPC-MESSAGE-VALIDATION

All IPC messages, descriptors and user-provided buffer metadata are untrusted input, including messages from otherwise trusted processes. Validation must be complete before a message is admitted to a service parser or used to authorize an operation.

- Define a versioned, fixed-width message envelope containing at minimum protocol version, header size, total message size, opcode, flags/reserved fields, request identity and bounded payload description. Field widths, byte order, alignment, maximum message size, maximum nested item count and supported versions are explicit per protocol.
- Reject truncated/oversized headers, unknown mandatory versions/opcodes/flags, nonzero reserved fields, invalid alignment, inconsistent header/total/payload lengths, duplicate or overlapping forbidden regions, malformed nested structures and unsupported encodings. Unknown optional extensions may be skipped only when their framing and full bounds are validated.
- Every offset/length calculation uses checked arithmetic before pointer formation or copy. Validate the complete half-open range, alignment, permitted address space, maximum size and ownership; reject integer overflow, wraparound, out-of-bounds and non-canonical addresses where applicable. Never trust a sender-supplied pointer as a kernel pointer.
- Small control-plane messages use fault-safe copy-in to trusted storage before parsing. Do not hold an IPC queue lock while copying user memory. Do not retain an unpinned user pointer after admission.
- Large data-plane payloads use an explicit shared-buffer capability/object with direction-specific rights, owner, generation, size, page alignment, lifetime and synchronization contract. Pin/reference the pages for the complete operation; validate mapping permissions and ownership at admission and use. Revoke only after all users/leases drain.
- Prevent TOCTOU by parsing a trusted snapshot, copying the relevant control metadata, or using immutable/sealed ownership-protected buffers. A buffer that the sender can mutate concurrently after validation must not be trusted for later authorization or bounds decisions.
- Nested offsets are relative to a validated containing message/buffer, not arbitrary process addresses. Validate each nested range independently, cap recursion/depth/count/work, and reject cyclic or aliased structures unless the protocol explicitly permits them.
- Message validation does not grant authority. Endpoint, process/service generation, capability rights and object identity are checked independently. Validation failure has no partial side effect and does not publish partially parsed output.
- Apply per-client and per-endpoint byte/message/queue budgets. Exhaustion returns bounded backpressure or a deterministic resource-limit error; it must not allocate without limit or starve unrelated endpoints.

Required tests (stable IDs): IPC-MSG-001 truncated header; IPC-MSG-002 oversized total/header/payload; IPC-MSG-003 unknown mandatory version/opcode/flags; IPC-MSG-004 nonzero reserved fields; IPC-MSG-005 checked offset-plus-length overflow; IPC-MSG-006 unaligned or non-canonical address/range; IPC-MSG-007 nested item count/depth limit; IPC-MSG-008 forbidden overlapping/aliased payload regions; IPC-MSG-009 forged capability or insufficient rights; IPC-MSG-010 stale endpoint/request generation; IPC-MSG-011 concurrent sender mutation after validation; IPC-MSG-012 unmap/page fault during safe-copy; IPC-MSG-013 shared-buffer permission/direction mismatch; IPC-MSG-014 per-client/per-endpoint queue or payload quota exhaustion; IPC-MSG-015 malformed input rejected without partial side effect; IPC-MSG-016 integer-width conversion/truncation at ABI boundary; IPC-MSG-017 malicious cyclic/nested descriptor graph; IPC-MSG-018 shared buffer released while a consumer reference is active. Minimum E3; target E4 runtime permission, buffer-ownership, TOCTOU and failure-injection evidence.

Control-plane messages should normally use safe-copy. Zero-copy is an optimization for measured data-plane workloads only and requires explicit ownership, pinning, mapping, synchronization, revocation and crash-recovery contracts. DMA buffers remain governed by the separate device/DMA/IOMMU contract; ordinary IPC shared memory does not implicitly authorize device DMA.

C-01 through C-03 are DESIGN FINALIZED as contracts in this specification. Their implementation status remains NOT_VERIFIED. The remaining Batch C invariants (capability transfer over IPC, in-flight lifetime, cancellation, OUTCOME_UNKNOWN, service recovery, generation isolation, queue bounds and priority/deadlock behavior) remain separate follow-on contracts and must not be inferred complete from C-01–C-03.

## 5. Filesystem, VFS and storage

### 5.1 Architecture and ownership contract

**Target:** VFS and ProsenjitFS execute as restartable user-space services/providers. ProsenjitFS is the native filesystem format/provider; it is not required to execute in kernel mode. The kernel remains the final authority for capabilities, address-space isolation, page pinning, block-device object access, DMA/IOMMU and interrupt enforcement.

Ownership is separated as follows:

- **Kernel:** memory/address-space and IPC primitives; capability and object enforcement; block-device capability validation; DMA/IOMMU/IRQ authority and safe reclamation. No general pathname namespace or filesystem policy engine is required in the kernel.
- **Storage/Device Service:** partition discovery policy, block request queueing, device lifecycle and block-device client protocol, using kernel-issued capabilities.
- **VFS Service:** mount namespaces, path resolution, vnode/file handles, guest-neutral filesystem operations, permission-policy orchestration and provider lifecycle.
- **ProsenjitFS Service/Provider:** ProsenjitFS on-disk format, allocation, metadata, journal, recovery and native filesystem semantics.
- **Compatibility providers:** FAT32/exFAT and future formats behind the same versioned provider contract. A linked provider registry is not process isolation.

The current repository has kernel-resident VFS/ProsenjitFS foundations. This is transitional implementation state and must not be confused with target ownership. Preserve and test the existing implementation until Phase 1 process/capability foundations, Phase 2 object lifetime and Phase 3 IPC/service contracts are ready. Migrate in bounded stages; never create duplicate parallel VFS or filesystem authorities. A user-space service receives no raw kernel pointers, arbitrary physical addresses or unmediated DMA authority.

Authorization is layered: VFS applies namespace and filesystem policy; the kernel independently validates the capability and enforces the underlying object, memory and device boundary. Neither layer substitutes for the other.

### 5.2 ProsenjitFS 1.0 release contract

- Validated format/mount and on-disk version/feature checks.
- Bounded inode/block allocation/release; detect invalid, duplicate, out-of-range references.
- Create/lookup/enumerate/rename/remove files and directories with correct parent/namespace behavior.
- Open/read/write/seek/truncate and supported metadata; deterministic unsupported errors.
- Space accounting and allocation consistency.
- Journaled transactional metadata; interruption/replay and malformed-journal tests.
- Strict reserved/padding bytes in v1 structures: journal unused target slots/trailing bytes, commit padding, extent records, directory entries/indexes and superblock padding; inode writer rejects mode bits outside 0777 and nonzero reserved bytes before I/O.
- Checksums/corruption detection where defined; never claim physical power-loss durability without physical flush testing.
- Mandatory enforced permissions: persistent UID/GID/mode or documented equivalent plus trusted VFS/kernel authorization on every relevant operation; owner/group/other read/write/execute, directory traversal/list/create/delete/rename and authorized chmod/chown. Unknown identity/auth state defaults deny. Denied operations must not mutate media.
- Document max file/directory size, extents, link semantics, timestamp precision, concurrency and durability limits. Do not promise POSIX completeness, hard links, ACLs, quotas, snapshots, compression or concurrent safety without tests.

#### 5.2.1 ProsenjitFS v1 on-disk layout and format invariants

All filesystem blocks equal the underlying block-device sector size: powers of two from 512 through 4096 bytes. The v1 volume layout is:
1. Block 0: primary superblock.
2. Block 1: redundant superblock.
3. Redo journal.
4. Persistent block-allocation bitmap.
5. Persistent inode-allocation bitmap.
6. Inode table.
7. Remaining file, directory-index and extent data area.

The formatter records every metadata region in the superblock. Mount must not infer fixed metadata offsets beyond the two defined superblock locations. The superblock contains magic, format version, feature flags, UUID, block size, total block count, journal/bitmap/inode-table regions, root inode, transaction sequence, maximum inode/file limits and CRC32C.

Validate the two superblocks independently:
- If both are valid and byte-identical, use the volume normally.
- If exactly one is valid, expose only a degraded read-only mount; do not silently rewrite the other copy.
- If both are invalid, reject the volume.
- If both are individually valid but disagree, reject the volume. Never guess which layout is authoritative.

V1 inodes use persistent 64-bit identifiers and include type, mode, UID/GID, link count, generation, size, allocated bytes, timestamps, parent inode, extent-list head, directory-index root, feature flags and CRC32C. Vnode handles retain the inode generation; stale generation/type mismatches fail with a stale-handle error. Deletion and reuse advance generation so old handles cannot alias new objects.

File data uses a persistent linked extent list. Directory indexes use deterministic hash buckets and linked directory-entry blocks. V1 names are exact UTF-8 byte sequences: case-sensitive, no Unicode normalization; reject invalid UTF-8, NUL and path separators. Directory entries must refer to allocated inodes, match the inode type, and name the containing directory as parent; reject direct self-links. Directory-index owner inode, checksum, format version, generation and bucket heads are validated.

Strict v1 record semantics:
- Superblock fixed header is 132 bytes; remaining block padding is zero.
- Extent record is 44 bytes; remaining block padding is zero.
- Directory-entry record is 288 bytes; remaining block padding is zero.
- Directory-index fixed structure is 284 bytes; remaining block padding is zero.
- Journal headers require unused target slots and trailing bytes to be zero; commit records require zero padding after the fixed structure.
- Directory-entry reserved flags and all reserved inode fields must be zero.
- Inode semantic validation rejects unknown type/flag values, zero generation, out-of-range parent, invalid link count, unsupported mode bits outside 0777, directory file-data fields, non-file sparse flags, and non-directory directory-index pointers before public writes reach I/O.

#### 5.2.2 ProsenjitFS transaction, integrity and allocation contracts

V1 uses a redo journal containing complete replacement images plus a CRC-protected commit record. The commit sequence is:
1. Construct all metadata images in bounded staging memory.
2. Invalidate the reused commit slot and flush.
3. Write journal header and images; flush.
4. Write the commit record; flush. This is the transaction commit point.
5. Write home blocks; flush.
6. Retire the journal header.

Recovery replays only a valid committed transaction. Replacement-image replay is idempotent. A missing commit marker or stale transaction ID is an uncommitted/torn transaction; a matching transaction ID with a contradictory record count is corruption. If a transaction fails after commit-record write is attempted, mark the current mount read-only until remount/recovery resolves ambiguity. Devices without a real flush callback return an explicit unsupported error; they cannot claim power-loss durability. File data is written and flushed before metadata publishes newly allocated blocks.

The read-only integrity scan checks inode records/bitmap, directory ownership and parent reachability, extent ownership, duplicate physical blocks, block bitmap agreement, reserved/tail bits and checked references. A diagnostic report may enumerate orphan inode/block candidates, but this is evidence only: the scan never reclaims, repairs or mutates the volume. Callers serialize scans against mutations. Full-volume mutation preflight remains required because a local per-inode check cannot detect unrelated orphan/alias corruption. A future targeted scan/cache is forbidden until an authoritative ownership index has mount validation, invalidation/generation, crash-recovery and corruption tests.

Raw block/inode reservation registries are mount-scoped volatile proof, never persistent ownership. They are cleared on remount/crash; an allocated-but-unpublished reservation then becomes an orphan requiring explicit recovery. Ambiguous persist-then-I/O-error results remain indeterminate and force read-only operation until recovery. Public metadata-only inode writes cannot publish extent/directory ownership; ownership-changing operations must atomically transact bitmap, extent/directory and inode metadata. Keep-size preallocation currently has a bounded eight-block request and atomically publishes bitmap, zeroed data, extent and inode metadata.

Append is serialized across EOF selection, allocation, data write and journal commit. Truncate-shrink is bounded by the journal transaction limit and must preflight the complete operation before home-block mutation. If the transaction cannot fit, return a deterministic overflow error without partial shrink. Stale handles, append races, partial-block tail isolation, allocator-output initialization, ambiguous commit recovery and every flush barrier require regression coverage.

#### Historical ProsenjitFS v1 gate snapshot (2026-11-14; not current-head CI)

The former filesystem audit recorded the following non-physical acceptance boundary on main commit 19a86627a57b75b15f1611650e6da897132b6e42, with Build/boot-test run 43616515858 and Security run 43616515843. These are historical exact-commit results only and must not be represented as checks for a later commit:

| Gate | Recorded result | Boundary |
|---|---|---|
| FS-01–FS-10 | Implemented / deterministic regression coverage | ProsenjitFS v1 format, mount, metadata, allocation, directories, file I/O, mutations, journal and recovery in the enumerated suite |
| FS-11 | Software-only PASS for enumerated paths | Does not prove physical ATA/xHCI behavior, physical flush durability, real DMA quiescence or hotplug |
| FS-12 | PASS for the v1 adversarial read-only integrity-scanner matrix | Report-only; no automatic repair or reclamation |
| FS-13 | PASS only within the documented single-CPU fail-fast VFS/provider lifetime contract | No arbitrary concurrent close/free, scheduler-aware blocking lock or SMP guarantee |
| FS-14 | NOT TESTED | Real physical-drive power-cut/recovery campaign only |

Re-run current exact-head checks before relying on this snapshot. A software-only PASS does not make the physical/hardware campaign complete.

#### 5.2.3 Native filesystem permission boundary and explicit v1 limits

V1 persistent UID/GID/mode fields are descriptive metadata; trusted kernel/VFS identity and capability policy remain authoritative. The implementation obtains identity from kernel-owned process state, never from caller-supplied UID/GID. Missing, invalid, quarantined or unsupported credentials fail closed. Owner/group/other read/write/execute checks apply to path traversal, open and later I/O, directory search versus enumeration, create/mkdir/unlink/rmdir/rename, both rename parents, truncate and read-only mount enforcement. Authorized chmod is owner-or-privileged; chown is privileged-administrator only. Denied operations must leave durable, volatile and dirty media unchanged.

Explicit v1 limits: only basic mode bits 0000–0777; no supplementary-group database, login system, umask, sticky/setuid/setgid semantics, ACLs, hard links, symlink creation/following, quotas, snapshots, compression or full POSIX identity semantics unless separately implemented and tested. A reserved symlink inode type is rejected at vnode materialization; never silently treat it as a regular file. Checksums detect accidental corruption, not malicious tampering/authenticity.

### 5.3 ProsenjitFS 1.1 encryption

Encryption is mandatory for the planned 1.1 release, but no implementation begins before threat model and on-disk format review. Use maintained vetted authenticated encryption; no custom crypto. Define entropy, key provisioning/unlock/rotation/zeroization, nonce uniqueness across overwrite/crash/replay, authenticated metadata/data, journal/recovery integration, wrong-key/tamper/partial-write behavior and fail-closed handling. Known-answer, fuzz, malformed-image, tamper, wrong-key, crash/recovery and key-handling failure tests precede kernel integration. Prefer a whole-volume/data-region crypto layer behind the block-device or volume interface over scattered per-file encryption calls, subject to a source-backed review of boot discovery, recovery and key-entry boundaries. Define algorithm/keyslot identifiers, salt/KDF parameters, key hierarchy, random-access nonce/tweak allocation, authenticated sector metadata, replay/rollback limits, key rotation and zeroization. Never embed a master key in source, kernel, bootloader or image. A password KDF does not replace a cryptographic entropy source. Existing hash/signature primitives (for example SHA-512 or Ed25519) are not authenticated encryption. The previous source audit found no integrated filesystem AEAD, password KDF or suitable filesystem CSPRNG; re-inventory the current crypto source/build before implementation. If any primitive, entropy or key path is unavailable, keep encryption Planned/Experimental and do not expose plaintext fallback.

### 5.4 External providers and removable media

- **FAT32/exFAT provider:** implemented through the pinned, patched ChaN FatFs R0.16 core, a bounded partition-local block adapter and the VFS provider. Provider tests and configured QEMU/CI mount, file/directory I/O, write/truncate, sync/flush, remount and persisted-readback paths were verified on the exact merged revisions recorded in the historical filesystem source (PR #443 merge 4bb8f1904ea30095d667b2743733d431854b29ab; PR #457 merge 9da428d3b1135483e88c74d1cb0c30e421333e3a). This does not prove physical USB support, all malformed-volume cases, or physical durability. Formatting remains disabled. Keep FatFs version/patch provenance and licensing pinned and reviewed.
- **USB MSC bootstrap:** xHCI No-op/port reset/slot/address/descriptor setup and BOT/SCSI INQUIRY/READ CAPACITY can publish an MSC block device in the tested QEMU path. Physical USB media operation, runtime disconnect/reconnect, surprise-removal handling and controller/DMA quiescence remain separate incomplete gates.
- **USB hotplug:** a bounded port-event polling primitive exists, but a long-lived interrupt-driven event worker, platform APIC/MSI/MSI-X delivery, safe disconnect-to-detach path, in-flight I/O drain, DMA/TD quiescence and generation-safe reconnect are not implied by that primitive.
- **EXT/EXT4:** future provider target; do not claim support without implementation and exact tests. APFS and Btrfs may be evaluated as later provider candidates under the same boundary; they are not current commitments or supported formats.
- **NTFS:** Unsupported on the current source/build baseline. Historical appendix text describing NTFS write functionality is superseded; no NTFS implementation source/build target is present in the reconciled filesystem source audit. Do not advertise NTFS read or write support.
- Unsupported or malformed filesystems fail closed; never auto-mount guessed format. Synthetic fixture/QEMU provider tests are not physical-device certification.

### 5.5 Filesystem transaction and recovery rules

Journal operations define commit point, flush barriers, replay idempotence, corruption policy, ambiguous flush behavior, rollback and dirty/read-only state. I/O error must not be conflated with corruption. Denied/failed operations preserve durable/volatile/dirty media state as required. Self-healing only repairs from independently verified redundancy; checksum alone cannot reconstruct. Scrub/repair is bounded, resumable, cancellable and lower priority than foreground I/O.

### 5.6 User-space VFS/ProsenjitFS migration contract

Migration is gated, not a big-bang rewrite:

1. Stabilize Phase 1 process, memory, capability, usercopy and device-trust foundations.
2. Stabilize Phase 2 typed-object and handle lifetimes.
3. Complete IPC endpoint/request/message contracts and service restart-generation behavior.
4. Define versioned VFS client, provider and block-device service ABIs; prove permission and capability checks at both VFS and kernel boundaries.
5. Port or wrap existing ProsenjitFS behavior without changing its on-disk format accidentally; preserve journal/recovery and corruption semantics.
6. Run differential format/mount/read/write/rename/truncate/journal/recovery and permission tests against the existing implementation and fixtures.
7. Inject VFS/provider/storage-service crash, timeout, cancellation, stale endpoint, partial commit and restart faults. Unknown commit outcome must remain explicit; do not replay non-idempotent writes without durable deduplication.
8. Switch the default mount path only after the new service passes the full gate. Keep a tested rollback path; remove the old kernel implementation only after parity and recovery evidence.

Stable test families must include service-crash recovery, stale service-generation rejection, capability denial, mount drain, open-handle lifetime, provider unregister, block-device revocation, journal replay and no-data-loss rollback. QEMU/software evidence does not prove physical-media durability or hardware DMA isolation.

## 6. Drivers, device broker and USB

Native driver registry, hardware-ID matching, lifecycle and device permission broker are native foundations; do not duplicate them. Foreign drivers remain separate compatibility paths.

### 6.1 Practical four-layer hardware coverage model

1. **Native drivers:** audited ProsenjitOS drivers for high-value hardware families (storage controllers, USB host controllers/HID, display/framebuffer and common NICs).
2. **Protocol/class drivers:** maximize coverage by implementing standard protocols once (USB HID, USB Mass Storage, AHCI, NVMe, standard framebuffer/display and standard network infrastructure) rather than writing a separate driver for every vendor.
3. **Compatibility adapters, in priority order:** first a declared, isolated **Windows UMDF 2 user-mode compatibility subset** for suitable device classes; later, narrowly scoped framework-specific WDM/KMDF research only after its separate Phase 10 gate. Linux driver compatibility is also a separate, explicitly scoped adapter path and never means loading arbitrary .ko code into the native kernel. A package or hardware-ID match never authorizes execution.
4. **Safe generic fallback:** use a validated class/fallback driver or leave the device unbound with a clear diagnostic. Classify devices as boot-critical, important or optional; failure of optional hardware must not hang boot or installation.

UMDF 2 is a compatibility target, not a claim that existing Windows UMDF binaries run today. Select an exact framework version and device class; specify host lifecycle, callbacks, queues, PnP/power, synchronization, object/reference semantics, request cancellation/completion, device interfaces, security and brokered resources. Reuse or binary compatibility requires separate ABI, licensing, provenance and test review. Never expose the native kernel or unrestricted device resources to the compatibility host.

Deterministic selection order: exact native hardware match → native class/protocol match → exact admitted compatibility-package match → compatibility class adapter → safe generic fallback → unbound with diagnostic. Specificity precedes origin preference so a generic driver cannot steal a more exact match. Device inventory reports bus/location, hardware IDs, selected driver/origin/version, trust, capabilities, missing capabilities and selection/fallback reason.

The installer/bootstrap environment must work offline and must not depend on the final desktop stack. Local media should contain the required native bootstrap drivers, generic class drivers, hardware-ID database, signed package metadata, compatibility adapter components and a bundle index. A vendor installer is never executed merely to obtain a driver.

### 6.2 UMDF 2 compatibility boundary and acceptance gates

UMDF 2 is the first Windows driver-framework compatibility candidate because it keeps the driver execution model in user mode. It is not a promise of universal UMDF binary compatibility. The initial target must name one exact UMDF 2 version and one device class, then define and test:

- Framework/host startup, device enumeration, PnP and power callback ordering.
- Driver object, device object, queue, request, completion and cancellation lifetimes.
- Synchronization/callback execution context, timeout and re-entrancy rules.
- Device interfaces, registry/configuration subset and per-device identity.
- Capability-scoped MMIO, IRQ and DMA/buffer access through the device broker; no direct raw physical access.
- Host crash, device reset, service-generation change, in-flight I/O drain and crash-loop quarantine.
- Package signature/provenance, dependency trust, architecture/version checks and rollback.

Unsupported WDF APIs, kernel-only callbacks, unsafe DMA paths or unmodelled PnP/power semantics are rejected deterministically. A UMDF package inspection result is not execution evidence. Exact supported framework version, device class and binary corpus must appear in the compatibility matrix.

### 6.3 Offline driver-package inspection and trust boundary

Accept local .exe, .zip, .cab and .inf as untrusted package containers for bounded inspection/extraction only. Determine actual format from content, not filename extension. Parse bounded INF manufacturer/model sections and hardware IDs without executing directives. Record package source, semantic version, SHA-256 identity, dependencies and signature/provenance evidence. SHA-256 is content identity, not publisher authenticity. Offline bundle entries are locators, not trust authorities; selection requires matching content identity and an admission-backed, verified active transaction with dependency trust. Deterministic candidate tie-breaks may use hardware-match score, semantic version, source precedence and package ID only after all trust gates pass.

Transactional package lifecycle is inspect → verify/admit → stage → bind through the approved adapter → health-check → commit. Failure means unbind/quarantine/rollback and restore the previous known-good driver; package retirement is separate and must respect active references/dependencies. Unsupported WDM/foreign driver models are rejected. The current registry/INF/NT metadata foundation is not an executable Windows driver runtime, and a .sys is never loaded into the native driver registry.

A four-layer strategy aims for maximum practical coverage and installation continuity, not literal 100% hardware compatibility. ReactOS may be studied as a public architectural reference; it is GPL-licensed and is not a runtime dependency or source-reuse permission. Direct code reuse requires explicit license approval.

### 6.4 USB/xHCI runtime gates

Every device resource has owner, type, range, grant/revoke and lifetime. DMA requires pinned pages, direction, device-specific map/unmap and IOMMU; without safe IOMMU use reviewed bounce buffers or deny. IRQ lifecycle includes register, mask, ack/EOI, deferred work, unregister and quiescence. MMIO/port I/O is brokered. Pending requests must cancel/drain before reset/unload. Driver crash requires capability revoke, outstanding I/O cleanup, DMA/IRQ quiescence, bounded restart and crash-loop quarantine.

#### Runtime acceptance gates

- Platform interrupt-controller foundation (APIC/vector/EOI/mask/routing), PCI MSI/MSI-X parsing and rollback before xHCI interrupts are enabled.
- IRQ handler only records bounded notification and acknowledges; no enumeration, block I/O or teardown in IRQ context.
- Worker wait/wakeup must prove no lost wakeup and avoid busy-loop/timer polling.
- Single event-ring consumer must preserve command/transfer completion TRBs; coalesced port events must not lose concurrent updates.
- Disconnect: stop new MSC I/O, drain references/requests, stop endpoint/slot via bounded commands, prove controller no longer owns TD/DMA before freeing rings/buffers/context; if uncertain, poison and retain DMA memory.
- Unregister block device and unmount only after VFS/storage users are quiescent. Reconnect uses fresh generation; stale completions rejected.
- QEMU/mock tests do not replace physical controller hotplug/DMA stress.

### 6.5 Current device/USB verification boundary

The existence of a native registry, hardware-ID matching, PCI enumeration, a device-grant table, xHCI bootstrap or USB MSC registration does not mean all device classes or foreign drivers are supported. QEMU/host self-tests are not physical hardware evidence. Do not claim runtime hotplug, surprise-removal safety, arbitrary DMA isolation, physical USB compatibility or SMP-safe device lifecycle until the relevant gates pass.

### 6.6 Reference hardware and device compatibility matrix

This matrix is the sole normative hardware-support inventory. Populate exact IDs and evidence as devices are tested; an empty or unknown row is not implicitly supported.

| Domain | Required matrix fields | Minimum evidence before Supported |
|---|---|---|
| CPU/platform | CPU vendor/family/model/stepping, required CPUID flags, physical-address width, microcode, chipset | boot, privilege, timer, interrupt, PMM/VMM and stress regression |
| Firmware | BIOS/CSM or UEFI version, ACPI revision/tables, GPT/ESP layout, Secure Boot state | producer-specific cold/warm boot, memory ownership, install/repair/recovery |
| RAM | installed size, usable/reserved map, DIMM topology where relevant, tested physical-address range | allocation/touch/release across tested range, fragmentation, exhaustion and reservation tests |
| Storage | controller mode, PCI IDs, SATA/AHCI or NVMe revision, device model/firmware, media | identify/read/write/flush/trim as claimed, error/reset, crash recovery and physical-media evidence |
| USB | xHCI/EHCI/OHCI controller IDs, port/hub topology, device VID:PID/revision, class/protocol | enumeration, transfer, disconnect/hotplug, cancellation, reset, DMA/IOMMU or safe-bounce evidence |
| Network | Ethernet/Wi-Fi controller IDs, firmware, PHY/AP/security modes | link, DHCP/static configuration, IPv4/IPv6 as claimed, throughput, reconnect, suspend/resume |
| Bluetooth | controller IDs/firmware, HCI transport, profiles | pairing, reconnect, input/audio profiles individually |
| GPU/display | GPU IDs/revision, firmware, display connector/mode, backend/driver, monitor | framebuffer/display modes, acceleration API/version, reset/device loss and isolation |
| Audio | codec/controller IDs, firmware, endpoints | playback/capture, format/rate, hotplug, latency and recovery |
| Power/thermal | ACPI tables, battery/thermal sensor IDs, firmware methods | safe telemetry, idle, suspend/resume, thermal transitions and failure fallback |

Each matrix entry also records OS commit, compiler/build, BIOS/UEFI configuration, driver/provider version, test IDs, test level (static/host/QEMU/physical), date, outcome and known limitations. Use the support tiers in MASTER-PLAN.md §6. Do not claim a device class is Supported based only on a successful PCI enumeration or a QEMU-emulated device.

**Initial profile policy:** x86-64 only; start with one reproducible QEMU profile and a small set of named physical reference systems. Exact CPU flags, minimum RAM, storage controller and graphics requirements remain TBD until implementation and hardware evidence establish defensible values. Publish those values in release notes; do not invent them in advance.

## 7. Linux/POSIX compatibility contracts

Separate Linux loader/startup, syscall namespace, FD table, errno and signal model from native ABI.

For each declared target define:
- x86-64 syscall number and calling convention; argument widths and return/error semantics.
- ELF startup registers, stack, auxv, TLS, interpreter/dynamic-loader policy.
- Linux FD/file-description, close-on-exec, dup, pipes, sockets, polling/epoll, mmap flags and file offsets.
- errno translation, signal dispositions/masks/pending delivery, signal frame and restart semantics.
- clone/fork/thread/process lifecycle, futex and atomic/memory ordering.
- VFS mount namespace, path/link/permission behavior.
- deterministic Linux-visible error for unsupported syscall/API.

No syscall-number passthrough. No Linux-compatible label from a static ELF parser or one simple binary.

## 8. Windows PE/Win32/NT application contracts

### 8.1 PE loader

User-space PE32/PE32+ loader validates DOS/PE headers, machine/optional-header sizes, section bounds/alignment, image size, entry RVA, relocation blocks, imports/exports, forwarded/delay imports, API sets, TLS, exception directory/unwind metadata, load config and image protections. Checked arithmetic on every range. Reject unsupported architecture/features explicitly. W^X and per-section protection. Fuzz parser and loader. Kernel PE metadata inspection is not the user-space loader.

### 8.2 Windows process/runtime

Define Windows process entry, PEB/TEB, TLS, loader state, DLL lifetime, thread creation, synchronization, waits, async I/O/cancellation, file sharing/locking, UTF-16 path and error/status semantics. Preserve HANDLE type/access mask/inheritability/duplication/close semantics. NTSTATUS and Win32 LastError are separate. Registry is a virtual service with hive/key/value types, per-user/app views, supported WOW64 views, ACL/access, enumeration, transaction/flush/recovery and handle lifetime.

### 8.3 SEH and exception mapping

Kernel captures sanitized fault event. Linux signals and Windows SEH are separate adapters. Windows x64 SEH requires exception record/context, dispatcher, language-specific handler metadata and correct unwind info; page-fault detection alone is not SEH. Corrupt metadata, nested faults and handler failure fail closed. User handlers cannot resume invalid/privileged context.

### 8.4 DLL resolver

Deterministic per-process search order, sandboxed app-private paths, architecture/version/provenance checks, API-set and forwarded export rules, delay-load behavior, refcount/unload lifetime, no path traversal or global DLL replacement. Only implemented exports resolve as supported; unsupported APIs return documented errors.


> **Source-PR preservation note — PR #649:** This subsection carries forward the full technical intent of the Windows DLL/API-set symbol-resolution plan: guest DLL/API-set identity, name and ordinal imports, function/data distinction, forwarded exports, delay-load and dynamic lookup, deterministic per-process resolution, versioned dependency/symbol registry, app-private dependency isolation, module lifetime/refcount/unload behavior, rollback and the acceptance corpus. PR #649 remains a traceable source proposal; this specification is the canonical maintained contract, not a claim that every resolver feature is implemented.

#### 8.4.1 Windows symbol identity, registry and import audit

A Windows import is resolved by its guest module identity and ABI contract, not by a global function-name lookup. The symbol key includes:
- importing DLL or API-set contract, architecture/bitness and applicable version/context;
- symbol kind (name or ordinal) and function-versus-data export;
- forwarded-export/API-set resolution chain;
- requesting process/package identity and app-private dependency scope;
- selected compatibility module/export implementation and its ABI/signature/semantic contract.

Maintain a versioned Compatibility Symbol Registry. Each entry records guest module/contract identity, architecture/context, export name or ordinal, symbol kind, calling convention and ABI/signature reference, observable Windows semantics and error behavior, native adapter/service target, dependency/version constraints, support state and exact test/source evidence. Guest Windows identities remain separate from native ProsenjitOS symbol names. Unknown or ambiguous exports remain unsupported; never substitute a same-named export from an unrelated DLL.

A bounded offline PE import/export audit tool should inventory normal and delay-load imports, name/ordinal imports, exports, forwarded exports, API-set references where discoverable, architecture and dependency graph without executing the image. Its report distinguishes implemented-and-tested, partial, stub, missing, unsupported-by-policy and unverified. Parser output or a registry entry is not proof of runtime compatibility.

The runtime resolver uses the same policy for static imports, forwarded exports, API-set contracts, delay-load and dynamic lookup (including the supported subset of LoadLibrary/GetProcAddress behavior). Resolution is deterministic, per-process, architecture-aware, sandbox-aware and resistant to DLL search-order hijacking. Bound forwarder/API-set cycles and recursion depth. Preserve module reference counts, initialization order, TLS/module callbacks, unload semantics and rollback after partial load. Missing, malformed, ambiguous, version-incompatible or denied symbols return deterministic guest-visible errors; no false-success stubs.

The public [AnyPS5 repository](https://github.com/boykopovar/AnyPS5) may be studied as an architectural/behavioral reference for relinking and import-audit techniques only. Its PS5-specific NID format is not a Windows identifier. Do not copy source, generated databases, proprietary material or binaries; record the exact upstream revision and license before considering reuse.

Acceptance corpus: name and ordinal imports; duplicate symbol names in different DLLs; forwarded exports; API-set contracts; delay-load and dynamic lookup; missing/ambiguous exports; architecture/version mismatch; cyclic forwarders; malformed tables/overflow; unsafe search paths; app-private dependency isolation; module initialization/TLS/unload; reference-count and partial-load rollback; deterministic unsupported diagnostics.

### 8.5 Windows application installation and Microsoft 365 target

The installer frontend is a native user-space application manager; it does not execute Windows installers outside the Windows runtime. Determine actual file format from bounded content inspection, not filename extension. Stage input in quota-limited storage; validate PE/MSI/archive structure; compute content identity; verify publisher/signature when supported; show publisher, permissions, dependencies, architecture, compatibility tier, disk/network needs and unsupported capabilities before execution.

Create a separate least-privilege application profile/prefix with explicit filesystem, registry/configuration, IPC, device and network permissions. Resolve dependencies only from trusted, versioned sources; never download arbitrary DLLs or silently substitute host libraries. Execute only after the PE architecture, loader features, API surface and dependencies pass preflight. Record files, registry-like state, services, shortcuts, file associations and install actions in a transaction manifest. Run post-install smoke tests; commit only after health checks; otherwise rollback what is safely reversible and report exactly what could not be restored. Uninstall preserves user data by default and respects running processes, open handles and shared dependencies.

An .exe may be a console program, GUI app, self-extractor, updater, driver installer or malicious payload; extension alone is not evidence of installer type. MSI database parsing is separate from executing custom actions. MSI custom actions are untrusted arbitrary code; general MSI support requires explicit transaction, rollback, upgrade, repair, custom-action and uninstall tests. No implicit elevation, no Wine or VM fallback, and no Windows kernel-driver installation through the application path.

Microsoft 365 Apps / Office is an explicit long-term compatibility target, not a current support claim. The target is the latest Microsoft-supported package the user is eligible to install, with supported update-channel selection. Office perpetual editions and Microsoft 365 subscription deployments are distinct. The Office Deployment Tool is a Windows deployment executable, not a cross-platform runtime; no proprietary Microsoft components may be copied or redistributed without rights. Before attempting install, preflight the exact Office build's PE/Win32/COM/Click-to-Run/licensing/activation, update service, fonts, printing, dialogs, WebView/browser and graphics dependencies. If any mandatory dependency is unsupported, stop before install and list the blockers. A compatibility claim requires tested Word/Excel/PowerPoint/Outlook launch, sign-in/activation, open/save, fonts, printing/export, update and restart behavior for the exact Office build/channel/architecture and ProsenjitOS/WinBridge revision. Outlook additionally requires explicit MAPI/COM and mail-protocol coverage, account/profile/authentication lifecycle, message and attachment handling, calendar/contacts, offline cache/reconnect, search and data-file compatibility; unsupported add-ins and Exchange-specific behaviors must be listed rather than assumed. Browser-based Microsoft 365 is a separate web-app option, not desktop Office. OneDrive sync is a separate service/API compatibility target.

## 9. CPU DBT/JIT cross-ISA contract

Same-ISA supported code executes normally; DBT is optional cross-ISA work. A cross-ISA target declares source/host ISA, bitness, endianness, ABI, CPU features and execution mode. Requirements:
- guest register/vector/flags/floating-point state;
- instruction semantics, atomics, memory ordering, exceptions and alignment;
- guest syscall routing through Linux/Windows adapters;
- code-cache ownership, invalidation on write/unmap/protection changes, cross-thread synchronization and instruction-cache maintenance;
- W^X-safe JIT, bounded cache, sandboxed generated code and no added kernel/device authority;
- CPU feature detection; emulate or reject unsupported instruction deterministically;
- differential interpreter/reference tests, decoder fuzzing and malformed/privileged/undefined instruction tests;
- workload performance baseline; performance is not a compatibility claim.

## 10. Graphics, audio, input and media API contracts

**Graphics**
- Native display/window and GPU broker are authoritative.
- Exact API version/feature tier per Direct3D/OpenGL/Vulkan frontend, GPU, driver and backend.
- Validated command/resource handles, GPU memory budget, cross-process isolation, fences/semaphores, shader compiler/cache invalidation, presentation, resize, device loss/reset and teardown.
- Software renderer fallback is explicit and cannot claim hardware acceleration or equivalent feature/performance.

**Audio**
- Endpoint enumeration, format negotiation, clock/timestamps, buffer size/latency, callback/event lifetime, shared/exclusive policy where applicable, hotplug, cancellation and permission errors.

**Input**
- Keyboard layout/scan codes, pointer capture, focus, clipboard, HID/controller identity, hotplug and guest event semantics.

**Media**
- Exact container/codec/profile/bit-depth support; parser sandboxing; licensing/provenance; hardware decode/encode capability and protected-content limitations. Filename extension alone never proves codec support.

## 11. Packages, application manager and installation

Manifest fields include package/app identity, publisher/provenance, digest/signature, architecture, version, dependencies, file list, capabilities, resource budgets, entrypoint and update channel. Verify trust and dependency graph before staging. Install transaction: inspect → verify → stage → health-check → commit; failure rolls back to known state. Update stages new content side-by-side, validates it, switches only at commit, then retires old version when references are gone. Uninstall accounts for running processes, open handles, shared dependencies and user data. Installer custom actions are untrusted and sandboxed; no implicit elevation. Recovery journal records transaction identity and exact progress.

## 12. Security and autonomous threat response

### 12.1 Identity and policy

Identity includes process/app/package/user IDs, trust state, capability set, sandbox profile, resource limits and audit context. Human-facing account roles include at least Limited User and Super User, but role labels are not authority: actual access is derived from kernel-enforced capabilities and scoped policy. Elevation is explicit, narrow, attributable and revocable. Kernel enforcement is final authority. Unknown identity, malformed policy or unavailable mandatory check fails closed.

### 12.2 Threat classification

Unknown does not mean safe or malicious. Combine provenance, hash/signature, process ancestry, capability changes, filesystem/persistence/network behavior, event sequence/time, resource sensitivity and security-tamper signals. Previously trusted processes remain monitored. Correlate process causality, not a single indicator only. Bound and rate-limit telemetry.

### 12.3 Autonomous containment

Allowed actions are narrow: allow, monitor, restrict, quarantine, block/terminate, isolate network, revoke selected capabilities, protect resource, request safe recovery. AI may recommend/request actions through policy API but has no arbitrary kernel code, memory write, self-granted capability or monitor-disable authority. Kernel validates caller, target and permitted action. Deterministic controls continue when AI is unavailable. High-confidence critical behavior may be contained without human approval; low-confidence unknowns are monitored/restricted to reduce false positives.

### 12.4 Evidence and recovery

Incident record: timestamp, process/parent identity, executable provenance, triggering events, correlated sequence, risk/confidence, deterministic policy result, AI assessment if used, action, resources and recovery result. No secrets/private buffers. Recovery: Detect → Verify → Repair → Verify → Rollback. Destructive repair disabled by default; repair requires verified good redundant copy.

## 13. Health monitoring and crash diagnostics

Health states: UNKNOWN, HEALTHY, DEGRADED, CRITICAL, FAILED. Domains: CPU/scheduler, memory/heap, storage/block device, filesystem/VFS, kernel faults, drivers/devices, thermal/power where sensors exist, and network only where real link/packet counters exist. Missing sensor/counter is unavailable/UNKNOWN, never HEALTHY. Use cumulative counters, bounded snapshots, event-driven fault notifications and on-demand diagnostics; proposed periodic sampling intervals are not implemented unless a scheduler is explicitly added.

Target pipeline: kernel typed counters/snapshots → bounded event ring → user-space health collector → structured local event/log backend → bounded persistent history → CLI/GUI/API consumers. Events include sequence, monotonic timestamp, severity, category, source, code and bounded values. Track event drops/loss explicitly. Never infer packet/link/throughput health from PCI discovery alone.

The existing foundation includes a bounded structured health-event ring, heap/event/drop snapshots, boot-time self-test, deterministic bounded diagnostic export, central kernel log facade and bounded VFS-backed rotation/retention when a writable mount exists. VFS mutation/directory counters and selected security/driver lifecycle events are instrumented. This does not prove a complete user-space service manager/collector, full network-stack telemetry, thermal sensors, general process/service health, or production panic-path disk persistence. Fatal exception capture must not perform VFS/block/ATA I/O; safe-context deferred persistence and raw crash-record infrastructure are separate from proof of reboot-surviving fatal-path persistence.

Monitoring is non-authoritative for boot/storage correctness and must never become a boot dependency. No dynamic allocation in panic/IRQ telemetry, no blocking filesystem I/O in interrupt/fatal context, no recursive logging, no unbounded queues, no secrets/private buffers/raw kernel pointers. Queue overflow increments a loss counter; persistent-sink failure must not break the in-memory event path. Recovery must be independently verified and never triggered destructively solely by a monitoring signal.

## 14. Directory and subsystem ownership

The repository code layout is authoritative for current source placement; inspect the live tree and build rules before edits. Target subsystem ownership is defined by ARCHITECTURE.md and the contracts below. Current code location does not override target ownership.

- boot/: firmware entry, BIOS stages, boot protocol producers/adapters.
- kernel/: privileged primitives, scheduler, memory, process/thread, syscall, object/capability, IPC, HAL/device authority and transitional kernel-resident VFS/ProsenjitFS foundations.
- include/ and kernel/include/: shared ABI and kernel interfaces; version and ownership explicit.
- user/: target VFS, ProsenjitFS and storage/device services; runtimes, desktop and compatibility frontends.
- tests/: host unit, parser, fuzz, fault-injection and regression fixtures.
- scripts/, Makefile, .github/workflows/: reproducible build/test integration.
- docs/: three core design documents, accepted architecture decisions and dated evidence/audit history.

Do not move code solely to make directory names match the target. Service extraction requires versioned IPC ABI, process isolation, capability-scoped block access, usercopy/shared-buffer lifetime, crash recovery, restart-generation handling and regression coverage. Do not infer role from directory name alone.

## 15. Required test taxonomy

For every subsystem, tests cover:
1. Valid/minimal supported path.
2. Malformed/truncated/unknown-version/overflow input.
3. Boundary sizes, alignments, maximum/minimum values.
4. Permission/capability denial and cross-process isolation.
5. Resource exhaustion and queue saturation.
6. Timeout, cancellation, peer/device/service death.
7. Partial construction, rollback, retry and exactly-once teardown.
8. Concurrency/race tests where concurrency is enabled.
9. Integration and end-to-end application/device tests.
10. Exact commit, environment, test ID, expected/actual and failure trace.

A test not run is NOT RUN with reason. Queued, skipped, cancelled-before-steps, runner unavailable or old-head green is not PASS.

## 16. External code, licenses and provenance

Use upstream projects as research inputs only after identifying license, exact version/commit, transitive dependencies, cryptographic provenance, security history, architecture fit, maintenance status and test strategy. No proprietary OS source/binaries or protected implementation. Any code import requires license compatibility, attribution, security review, isolation review and approved maintenance owner. Reference-only does not authorize vendoring or runtime dependency.

## 17. Cross-cutting implementation rule

Architecture is not “perfect” because the document is long. It is acceptable when every interface has a single owner, every request has an authority path, every resource has a lifetime, every failure has a deterministic outcome, every security boundary is enforced, every fallback is visible, and every claim is backed by exact source and tests. Unknown behavior remains explicit and unsupported until proven.


## 18. Desktop Management Layer and user-session services

Desktop/session orchestration is user space. Kernel core must not contain a desktop environment, compositor, window manager, Xorg/X11 server, Wayland compositor, desktop shell or desktop applications.

The Desktop Management Layer (DML) is a replaceable userspace coordinator. It owns:
- installed desktop/session registry and validated manifests;
- dependency and ABI compatibility checks;
- default-session selection and session launch;
- user/session identity, environment and explicitly inherited capabilities;
- service readiness, startup/shutdown, logout and bounded restart;
- diagnostics and recovery state.

It does not own privileged display registers, raw input hardware, unrestricted package writes or kernel policy. Display/input services and device brokers retain narrow mechanism ownership. Prefer compatible mature Xorg/X11 or Wayland components and an initial XFCE integration over creating a new windowing system. Additional desktop environments are added only after a real boot-to-session path is verified. XFCE is the initial desktop integration candidate; KDE Plasma, GNOME and other environments remain later candidates, not current support claims.

A desktop manifest declares package identity/version, entry point, required/optional services, dependency constraints, supported ABI/features, session environment, capability requests, resource expectations, health-check and shutdown hooks. Parsing is bounded and schema-strict. Dependency resolution rejects cycles, conflicts, missing capabilities and incompatible versions before changing the active session.

One authoritative owner exists for each display device, input device, seat/session, audio device, package database and desktop-session state. Use explicit leases/handles and deterministic handoff. Separate per-user/session state from system-wide state. A crashed/wedged optional service cannot panic the kernel; deadlines, cancellation, queue limits, restart budgets and crash-loop quarantine are mandatory.

Desktop acceptance includes ABI compatibility, service dependency/cycle/readiness, clean shutdown, crash/hang/restart, cross-user isolation, package signature/hash/path traversal, rollback, malformed manifest, boot-to-login, rendering/presentation, keyboard/pointer/focus, terminal/app launch, logout/session switch and performance baselines. A host-side DML registry test is not a running desktop.

## 19. Detailed autonomous security policy and threat telemetry

### 19.1 Detection layers

Keep detection layers independent:
1. Identity/provenance: executable/object identity, digest, signer/provenance where available, parent, loader/source, user principal, capabilities and launch context. Identity is evidence, not permanent trust.
2. Pre-execution admission: policy, object identity/reputation, source, requested privileges, target context and protected-resource requirements. Admission never replaces runtime monitoring.
3. Runtime behavior: process create/exit, ancestry, image change, privilege/capability change, cross-process access, memory-sensitive operation, file create/write/rename/unlink, permission/persistence change, network connection and security tampering.
4. Sequence/causality: bounded event history to correlate process ancestry and ordered behavior rather than scoring unrelated events independently.
5. Resource sensitivity: ordinary cache, user document, boot/security policy, security monitor and filesystem journal/metadata have distinct impact classes.

Risk, confidence and impact remain separate concepts. A conceptual likelihood × confidence × impact score may be evaluated, but no unvalidated formula or vendor score is hard-coded as a universal truth. One weak indicator normally does not trigger irreversible containment. Confidence rises with independent corroborating signals, coherent process chains, protected targets and known attack patterns; it falls for expected trusted workflows and authorized administration.

### 19.2 Severity, actions and containment

Stable semantic severity classes: INFO, LOW, MEDIUM, HIGH, CRITICAL. Constrained actions: ALLOW, MONITOR, RESTRICT, QUARANTINE, BLOCK, ISOLATE_NETWORK, REVOKE_CAPABILITY, PROTECT_RESOURCE, REQUEST_RECOVERY. Actions are authenticated, authorized, target-validated, auditable and idempotent where possible.

For reversible cases, prefer observe → restrict → preserve evidence → isolate → quarantine → terminate. Critical active attacks may be blocked immediately when delay causes unacceptable harm. Network isolation is scoped narrowly (process, connection, endpoint, interface, system) and whole-system isolation is not the default. Preserve explicitly permitted telemetry/recovery connectivity only where policy allows.

Ransomware/mass-modification detection correlates write/rename/delete rate, distinct files, directory breadth, type/extension changes, content/entropy signals where feasible, process ancestry, user/session context, protected-resource sensitivity, time-window acceleration and journal/recovery state. Include benign backups, compilers, archive extraction, indexing and filesystem maintenance in false-positive tests. A single write event is not ransomware.

Injection/cross-process abuse correlates source and target identity, privilege relationship, memory access, executable-memory transitions, thread/process manipulation, ancestry mismatch and protected-target status. Persistence events record actor, mechanism, target, previous/new state, privilege, protection and authorization result.

### 19.3 AI decision API and authority

AI receives structured, minimized telemetry—not arbitrary kernel memory. Output is a typed request containing decision, confidence, reason code, evidence references, requested action and optional expiry. The security policy layer validates every field and target state. Deterministic policy wins if AI is unavailable, times out, returns malformed data or conflicts with mandatory policy.

AI must never write kernel memory, execute kernel code, disable mandatory security, remove audit evidence, grant itself capabilities, alter immutable security state, bypass authorization or directly manipulate filesystem recovery. AI can only request explicitly supported actions; kernel remains enforcement authority.

### 19.4 Telemetry, evidence and false positives

Bound maximum queue depth, event size, per-process/global rates, duplicate suppression, aggregation windows and priority classes. Critical security events outrank routine telemetry. Queue overflow increments explicit loss counters; the system must not claim complete telemetry after loss. Incident records include stable ID/sequence, monotonic timestamp, process/parent/object identity, principal, severity/confidence/impact, event/source/target, causal links, policy decision, requested/enforced action and recovery result. No credentials, tokens, private buffers or raw kernel pointers.

Measure benign workload interruption, false quarantine/block rates, detection/containment latency, recovery success, telemetry loss and CPU/memory overhead. Test administrative operations, development builds, backups, indexing, package management and normal bulk file work.

### 19.5 Recovery integration

Security submits a recovery request identifying affected resources; the filesystem/recovery subsystem independently validates journal/COW/snapshot state, ownership and consistency before restoration. Then restore, remount/reopen if required, verify metadata/data/journal and record the outcome. A successful request is not a successful recovery. Recovery failure cannot be hidden by the security layer.

## 20. Network, time, power and platform services

Network services own link, packet, socket and protocol state. Applications receive per-identity network capabilities/policies. A network device discovery event is not proof of link, packet or throughput telemetry. Unsupported network hardware leaves the OS locally usable where possible and reports network unavailable. Guest Linux/Windows socket behavior remains in the guest ABI adapters.

Time contracts distinguish monotonic time (timeouts, ordering, health) from wall-clock time (user display, certificates and audit correlation). Wall-clock corrections must not move monotonic deadlines backward. Time source absence or low confidence is explicit.

Power/platform services are userspace policy over kernel/HAL mechanisms. ACPI table parsing validates each table's signature, length, physical range, mapping and checksum; FACS has its own rules. Never dereference ACPI pointers before mapping and bounds validation. Suspend/resume requires quiescing DMA, devices, filesystems and services, saving state, restoring interrupt/timer/device ownership and validating every resumed service. A partial resume must enter a safe degraded/recovery path. Thermal/power telemetry is UNKNOWN when sensors are absent; never fabricate healthy values.

### 20.1 Platform service implementation and acceptance sequence

The contracts in this section define target behavior; they do not assert implementation. Implement in dependency order:

1. **Discovery and baseline:** ACPI/firmware table validation, PCI/device discovery, monotonic and wall-clock sources, basic network-link reporting and explicit UNKNOWN/UNAVAILABLE telemetry.
2. **Network foundation:** native Ethernet first on a named controller; IPv4/IPv6, DHCP/static configuration, DNS, socket service, per-identity policy and bounded diagnostics. Wi-Fi and Bluetooth are separate device/firmware/profile rows, not automatic consequences of Ethernet.
3. **Power policy:** ACPI power/thermal/battery reporting with safe defaults; no fabricated sensor values and no unsafe firmware method execution.
4. **Suspend/resume:** only after device drivers implement quiesce, DMA stop/revoke, state save/restore, interrupt/timer reinitialization and storage flush contracts. Test partial failure and safe degraded recovery.
5. **AI security service:** only after identity, policy, telemetry provenance, file admission, quarantine and recovery gates; local deterministic policy remains authoritative and functional without AI.
6. **Cloud sync adapter:** only after VFS, credentials, network, clock and crash-safe journal foundations; optional provider-specific integration, isolated from kernel and local filesystem availability.

For every step, the matching Master Plan platform milestone defines the release gate. Keep implementation state in dated evidence logs; do not change this normative contract to imply a feature is implemented.

## 21. ProsenjitFS post-1.0 feature dependency policy

The following are candidates, not commitments or current implementation claims. Do not begin a feature until its predecessor and format migration gates pass.

| Planned release slot | Feature | Required predecessor/gates |
|---|---|---|
| 1.1 | Authenticated filesystem encryption | Reviewed threat model/format, vetted AEAD, entropy/key provisioning, nonce uniqueness, authenticated journal/recovery |
| 1.2 | Extended attributes | Stable metadata format, bounded update and corruption tests |
| 1.3 | ACLs | Trusted identity and 1.0 default-deny authorization; cache invalidation |
| 1.4 | Advanced extent allocation | On-disk format/index, recovery and fragmentation baseline |
| 1.5 | CoW/reference-count foundation | Format migration, reference integrity, journal ordering, bounded reclamation |
| 1.6 | Snapshots | CoW/refcount lifecycle, crash recovery, isolation |
| 1.7 | Reflinks | Shared extent lifetime and write/truncate isolation |
| 1.8 | Sparse files | Hole read/allocation/truncate/seek/accounting semantics |
| 1.9 | Large-file optimization | Extent lookup and checked 64-bit offsets |
| 1.10 | Compression | Vetted codec, bounded decompression and worst-case resource tests |
| 1.11 | Quotas | Transactional user/group/project accounting |
| 2.0 | Parallel I/O | Lock hierarchy, lifetime, cancellation, backpressure and journal ordering |
| 2.1 | TRIM/discard | Device limits and post-commit free-range ordering; not secure erase |
| 2.2 | Online resize | Transactional grow; shrink only with proven tail relocation/absence |
| 2.3 | Storage pooling | Explicit concatenated/striped/mirrored layout and failure domains |
| 2.4 | Online scrub/verified repair | Repair only from independently verified redundant copies |

A release number is not evidence of approval or implementation. Defer if format, performance, hardware or test gates are not ready. Keep one principal filesystem capability per release. Storage pooling alone is not redundancy. Checksums detect but do not reconstruct corrupted data.

## 22. Security, performance and failure-domain acceptance

Security acceptance includes identity, process ancestry, privilege transition, injection, file/persistence/network correlation, tamper, queue flood, malformed AI output, AI timeout/unavailability, capability revocation, quarantine, recovery interruption and benign false-positive scenarios.

Performance is measured against a recorded build/machine/VM baseline, not invented universal thresholds. Track boot/session startup, idle CPU/RSS, input-to-visible latency, frame pacing, IPC latency/throughput, storage latency, queue depth, lock contention, package install/update and crash recovery. Bound every queue, buffer, manifest, parser work budget, dependency traversal, retry count and recovery batch. Optimize measured bottlenecks only.

### 22.1 Performance baseline and release budgets

For each named reference profile in §6.6, first collect repeatable baseline data; only then set numeric release budgets. Every budget record must specify workload/version, machine/device IDs, firmware, OS commit, compiler/build flags, power mode, cold/warm state, sample count, median and tail percentile (at minimum p95 where meaningful), variance, measurement tool and approved regression tolerance.

Required workload groups:
- firmware-to-login and warm reboot;
- idle CPU, memory footprint and background wakeups;
- input-to-visible latency and frame pacing;
- IPC round-trip, throughput and queue saturation;
- storage sequential/random latency, flush and recovery;
- network link/reconnect/throughput where supported;
- package install/update/rollback and crash recovery;
- suspend/resume and device reinitialization where supported.

A release may set different budgets per profile. A missing baseline is NOT MEASURED, not zero and not a pass. A regression outside the approved tolerance blocks release unless a named owner records a reason, impact and expiry for the waiver.

Every failure domain declares:
- resources it owns and may revoke;
- what happens on timeout, cancellation, crash, reset and restart;
- whether operation completion is known, cancelled or indeterminate;
- what state survives restart;
- how dependent services are notified;
- what is quarantined if safe cleanup cannot be proven.

No successful service restart or recovery request implies that the interrupted operation completed.


## 23. Security trust-state vocabulary and file-admission boundary

The security model distinguishes these trust states and never treats them as interchangeable: TRUSTED, VERIFIED, UNKNOWN, SUSPICIOUS and MALICIOUS. SHA-256 content identity and Digital signatures are separate evidence types; a digest proves content identity, not publisher authenticity. A local trust decision is not cryptographic signature proof. Offline provider adapters may supply reputation evidence but cannot grant authority or bypass local policy.

The File admission/security broker is the pre-execution and file-access policy boundary. It combines identity, provenance, digest/signature evidence, requested operation, process context, capabilities, policy and protected-target sensitivity. Behavior monitoring continues after launch; a previously TRUSTED process is not permanently trusted. Unknown is not automatically safe or malicious.

The Reason Ledger is bounded diagnostic/security provenance, not an authority source. Quarantine attenuates or contains a process; it does not elevate privileges. Security actions remain kernel-enforced and must be idempotent, auditable and safe on repeated requests. External reputation services (for example, VirusTotal- or Hybrid Analysis-style providers) are optional evidence adapters, never the sole trust authority or a kernel dependency. Prefer hash-only reputation queries; uploading file contents requires explicit user/OS policy authorization and data-disclosure handling. Offline operation must remain safe and deterministic.

**Malware containment tests** must include known/unknown/changed identity, benign and suspicious process trees, unauthorized privilege changes, cross-process access/injection, ordinary bulk file operations versus ransomware-like sequences, persistence, network correlation, monitor tampering, telemetry spoof/flood, AI unavailable/timeout/malformed/conflicting response, queue exhaustion, capability revocation, quarantine, and interrupted/failed recovery.


## 24. Cloud synchronization and external service adapters

OneDrive-style synchronization is an application/user-space service target, not a kernel filesystem or kernel networking feature. A sync provider uses authorized VFS/file handles, native network services, user identity and a provider-specific API adapter. It must not bypass file permissions or store provider credentials in application manifests, command-line arguments, public logs or unprotected files.

Required contracts before advertising a provider:
- user-consented authentication and revocable token storage in a protected credential service;
- provider identity, API version, account/tenant context and explicit data-transfer policy;
- selective sync roots, include/exclude rules, quota and bandwidth/resource budgets;
- upload/download state, resumable chunking, integrity verification and bounded retry/backoff;
- conflict detection/resolution, rename/move/delete propagation and version history policy;
- offline queueing, crash-safe journal, restart recovery and idempotent replay;
- safe handling of symlinks/reparse points, case/Unicode differences, long paths and filename collisions;
- placeholder/on-demand files only when VFS semantics can report hydration, offline and availability state correctly;
- explicit handling of sharing links, ACL/permissions, timestamps and unsupported metadata;
- data-loss protection: no remote deletion or overwrite based only on stale local metadata; preserve recoverable versions where provider semantics permit;
- privacy: remote AI/reputation/sync providers receive only data permitted by user and OS policy.

Tests include interrupted transfers, token expiry/revocation, duplicate events, clock skew, conflicting edits, partial writes, network loss, disk full, permission changes, provider outage, account switch and crash/restart. Microsoft 365 Office installation and OneDrive sync are separate compatibility targets; success of one does not imply the other.

## 25. Verified boot, updates and recovery chain

Long-term boot trust includes signed boot components, kernel and module integrity, Secure Boot integration where supported, measured boot where a trustworthy measurement root exists, anti-rollback policy and a recovery boot path. These are staged features, not claims of current support.

Production release hardening follows source review/tests → reproducible hardened build → artifact integrity/signing → verified boot/update → runtime policy. Keep security-critical source reviewable; do not rely on source secrecy or obfuscation as the root of trust. Separate debug symbols and diagnostic metadata from production artifacts where appropriate, minimize unnecessary exported symbols/interfaces, use architecture/toolchain-supported compiler/linker and memory protections, and avoid leaking secrets or sensitive internals through errors/logs. Never embed private signing keys, provider credentials, encryption master keys or long-lived secrets in the kernel, bootloader, repository or release image. Code secrecy is secondary to authentication, isolation, least privilege, memory protection, integrity verification and recovery. Reproducible artifacts should be independently verifiable where practical.

A system update transaction declares package identity/version, signature/hash, dependency graph, target slot/state, preconditions, commit point, rollback point and recovery action. Never overwrite the only known-good boot/recovery image before the candidate is validated. Anti-rollback must distinguish security downgrade prevention from legitimate recovery to a known-good signed version. Recovery media and update metadata are untrusted inputs and are parsed with the same bounds, signature and fail-closed rules.


## 26. Scheduler-aware synchronization and VFS/provider lifetime

A sleeping mutex is not a spinlock with thread_block/thread_wake added around it. The check-owner, waiter-registration, BLOCKED transition and scheduler handoff must be atomic with respect to unlock/wakeup. A naive implementation can lose wakeups or grant ownership to multiple waiters.

Before a scheduler-aware mutex exists, preserve the current documented fail-fast behavior where applicable: bounded atomic gate, contention returns a defined error (for example EBUSY), no indefinite spin while provider callbacks or storage I/O execute. Do not claim general concurrent filesystem teardown or SMP safety from atomic gates alone.

A future sleeping mutex defines:
- owner thread identity and FIFO or otherwise deterministic waiter queue;
- non-recursive acquisition policy (or explicit recursive semantics);
- one IRQ-safe scheduler/wait-queue guard covering ownership check, waiter registration, BLOCKED publication and scheduling handoff;
- unlock ownership transfer/reservation to one selected waiter while holding the same guard;
- stale/spurious wake rejection and ownership revalidation after wake;
- interrupt-context prohibition, prior interrupt-state preservation and no sleeping while holding scheduler guard;
- cancellation/removal of a terminating waiter before its metadata/stack is reclaimed;
- destruction only when unowned and waiter-free;
- lock hierarchy across VFS handles, filesystem metadata, scheduler guard, block device and allocator;
- no spinlock held across context switch, slow I/O or potentially blocking allocation.

IPC-specific current source behavior has historically used local interrupt disabling to protect waiter publication on the single-CPU path. This is not a universal wait-queue protocol and is not SMP proof. Re-audit current source before relying on any historical interleaving description.

### VFS/provider lifetime

These lifetime rules apply to the current in-kernel VFS/provider implementation and remain mandatory during extraction. The target user-space VFS/provider service must preserve equivalent or stronger admission, pinning, drain, generation and retry semantics across IPC and service restart; moving code to user space does not relax the lifetime contract.

Mount lifecycle distinguishes ACTIVE, DRAINING and inactive states and tracks active operations. New operations are rejected after DRAINING begins. Deactivation must not drop the mount-owned root reference until active operations are zero and the root has no external references. File/directory handle operations need bounded per-handle admission gates; re-entry/contention returns a defined error rather than spinning through provider callbacks.

Provider registry lifetime uses active-mount pins; unregister is rejected while a mount pin exists. Safe teardown order is provider sync → VFS deactivation/root teardown → provider unmount → provider pin release. If sync fails, mount remains active. If provider unmount fails after VFS teardown, retain association/pin and permit cleanup retry. FatFs disk binding tracks in-flight I/O and rejects unbind while operations remain; provider unmount rejects open files and syncs live file handles before device CTRL_SYNC.

These are the required lifecycle semantics, not a claim of general SMP-safe blocking teardown. Tests cover re-entry, mount teardown during lookup, stale handles, provider unregister while mounted, sync/unmount failures and retry, in-flight I/O/unbind, open-file sync/unmount and balanced pin release.

## 27. CI selection and verification policy

CI change selection is an optimization, never a relaxation of correctness:
- kernel source/shared ABI changes must compile and run the common ISO integration path;
- boot protocol/loader changes run both affected boot paths;
- storage/VFS/filesystem changes retain ISO and native BIOS persistent-disk coverage;
- CI selector/workflow changes run path-mapping and QEMU-timeout-policy tests and fail safe to the full implemented matrix when the base revision is unknown;
- security architecture checks validate the three core documents, but are not a source-code security analyzer;
- desktop/security host tests run when their source/build paths change;
- release validation runs the full supported build/boot/media matrix, including UEFI only when a UEFI loader exists.

A green architecture-marker check does not prove runtime security. A QEMU image test does not prove physical hardware. A workflow with no executed steps, skipped jobs, queued/cancelled-before-start runs or unavailable runner is NOT RUN, not PASS. Always record the exact commit and inspect job logs.


## 28. General AI API, provider and administrative-action contract

The ProsenjitOS AI API is an optional user-space service. It may use a local model, a user-managed LAN endpoint or a remote provider. The OS mediates provider authentication, network permissions, quotas, rate limits, privacy policy, data minimization, retention and audit. Applications do not receive provider API keys or long-lived credentials.

Each provider adapter declares protocol/API version, authentication method, data fields sent, model/provider identity, timeout, maximum request/response size, token/resource budget, retry policy and failure behavior. Provider responses are untrusted input: validate schema, size, encoding and references before use. Provider unavailability must not block boot, core OS security, local administration or recovery.

Natural-language system administration produces a structured plan, never direct shell execution. The plan identifies each operation, target resource, required capability, expected side effect, reversibility, data/network access and privilege level. Before execution:
1. Identify the requesting user and session.
2. Validate each action against deterministic OS policy and current capabilities.
3. Show a preview/dry-run for sensitive or destructive operations.
4. Obtain explicit authorization/elevation for each protected action; an AI cannot grant privilege or silently convert a Limited User into an administrator.
5. Execute through existing package, VFS, process, device or network APIs—never through arbitrary generated kernel commands.
6. Record bounded, privacy-safe audit events and verify the resulting state.

AI-generated output is a proposal, not authority. Destructive filesystem recovery, security-policy changes, credential access and driver/device administration require dedicated narrow APIs and policy checks. AI must not access arbitrary kernel memory, modify kernel code, disable security, alter audit history or bypass capability checks. Deterministic security policy continues when AI is absent or returns malformed/conflicting output.
