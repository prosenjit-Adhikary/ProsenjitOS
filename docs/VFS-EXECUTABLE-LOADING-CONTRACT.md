# VFS-Backed Native Executable Loading Contract

Status: partial kernel-internal implementation exists in PR #736; PR #737/#738 add fail-closed executable-trust admission gates. PR #739 prevents caller-supplied signing keys from authorizing executables. No trusted-key provisioning/store exists yet. This is not a public spawn syscall. PR #740 completes and validates the requested VFS-to-path-spawn failure-injection matrix, including image staging allocation failure and close retry. PR #743 adds a test-only registered in-kernel provider that supplies local-trust metadata only while a stable snapshot is held. Its valid ELF fixture exercises successful VFS path admission, transactional child publication, inherited root-mount ownership, process exit, wait/reap, and process/thread/mount-reference return to baseline. PR #747 extends this same test-only trust boundary into the boot scheduler: the existing lifecycle ELF is read through the VFS path-spawn adapter, then executed through the real CPL3 IRET scheduler path with timer preemption, syscall exit, wait/reap, and test-mount/provider cleanup. This is an integration regression only; no production provider is granted executable trust. PR #747 exact-head Build/Boot run #12979 (47144543240) and Security Architecture run #12467 (47144543047) passed on 3a2433f1d8043e0b2c2984155f6f19482d80dbbf, including both ISO and native BIOS QEMU boots.

Base implementation reviewed: PR #732 exact head `cf2095f79aebd9267fe50a19727d84c7e4e206a9`.

## Existing primitives confirmed in source

The current VFS already provides the building blocks below; do not duplicate them:

- `vfs_path_lookup()` performs bounded path traversal and checks search/execute permission on the root and traversed directories using the current process credentials.
- `vfs_file_open()` resolves a path, requires a regular file, checks requested read permission, retains the resulting vnode for the open handle, and invokes the provider's open callback.
- `vfs_file_read()` supports bounded reads through 32-bit or 64-bit provider offsets and returns an explicit byte count.
- `vfs_file_get_size()` obtains authoritative size from the open provider handle.
- `vfs_file_snapshot_lock()` requests provider-specific stable-read admission and fails closed when unsupported.
- `vfs_file_get_security_metadata()` requires an active snapshot and retrieves provider-backed local-policy evidence; VFS strips provider-supplied ELF-format and signature-validity flags.
- A provider may set `local_trusted` only when its registered, in-kernel provider object advertises `PROS_VFS_PROVIDER_EXEC_TRUST_AUTHORITY`; registration rejects this capability on userspace providers. Both metadata retrieval and the final admission API enforce the capability independently.
- `vfs_file_admit()` hashes the exact staged bytes and routes the metadata through the kernel admission broker; a caller-supplied `local_trusted` bit cannot bypass provider authority checks.
- `vfs_vnode_authorize()` can check execute permission against authoritative provider metadata.
- `process_spawn()` inherits and retains the parent's root mount, applies the parent's capability/syscall restrictions, and publishes only after image/thread preparation.
- `process_spawn_owned()` supplies kernel-owned process/thread descriptors and uses the transactional spawn/rollback path.
- `copy_from_user()` and `copy_to_user()` validate the complete user range before the fault-recovering copy.

Relevant source: `kernel/vfs.c`, `kernel/include/vfs.h`, `kernel/process.c`, `kernel/include/process.h`, `kernel/elf_loader.c`, and `kernel/usercopy.c`.

## Implemented kernel-internal path-backed spawn slice (PR #736)

The current implementation adds `process_spawn_path_owned()` and
`process_spawn_path_retry_cleanup()`. It is an internal kernel API only.

1. Require the current process to be the supplied active parent, require its execute capability, and capture/retain its root mount under the process IRQ guard.
2. Open the absolute path read-only through `vfs_file_open()`. Directory traversal and file read permission are checked in the parent's credential context.
3. Separately check execute permission on the opened vnode. The check is repeated after snapshot admission.
4. Acquire `vfs_file_snapshot_lock()`. Providers without this guarantee are rejected with `ENOTSUP`.
5. Obtain the authoritative size through `vfs_file_get_size()` while the snapshot is held. Reject zero-length and images larger than 8 MiB.
6. Allocate a kernel-owned staging buffer and perform one bounded read for the exact reported size. Any provider error or short read rejects the image.
7. Validate staged bytes with `pros_elf_validate()`; this establishes ELF-format validity independently of filesystem trust claims.
8. While the snapshot is held, retrieve metadata through `vfs_file_get_security_metadata()`. The VFS validates field ranges and strips provider-supplied format/signature flags. Unsigned local trust is accepted only as explicit provider-backed policy evidence.
9. Set format-valid only after ELF validation and call `vfs_file_admit()` on the exact staged bytes. Continue only for `PROS_FILE_ALLOW`; UNKNOWN/quarantine, suspicious, malicious, or unsupported metadata blocks spawn before child publication.
10. Close the VFS handle before process publication. Successful close releases the snapshot lock. Failed close preserves the stable slot and mount reference; the caller receives a cleanup token and must retry with `process_spawn_path_retry_cleanup()`.
11. Only after successful close and a final parent/root-mount consistency check call `process_spawn_owned()`. The existing transactional spawn path inherits the same root mount and publishes the child only after ELF/thread preparation and queue/registry admission succeed.

The current kernel heap virtual budget is 16 MiB, so this slice deliberately caps executable staging at 8 MiB rather than claiming the ELF loader's broader 32 MiB input bound. Allocation failure is handled without publishing a child. Two kernel-owned staging slots are available; slots with pending close retries remain occupied.

At present, FatFs implements snapshot locking, authoritative size queries, and a metadata callback that explicitly reports no authenticated local trust database. Consequently, FatFs-backed executable files evaluate to UNKNOWN/quarantine and are rejected by the path-spawn admission gate. This is intentional fail-closed behavior, not an implicit allow. Providers without the metadata callback also fail closed with `ENOTSUP`. PR #746 separately adds ProsenjitFS stable-snapshot and authoritative-size callbacks plus explicit UNKNOWN executable metadata on a sibling Draft/Open/Unmerged branch based on PR #745. It does not establish a production trust database or authorize execution. Its exact-head Build/Boot run #12974 (47141544079) and Security Architecture run #12462 (47141544511) passed; production trust remains blocked.

**Admission limitation:** the metadata-only path can authorize an unsigned image only when a registered in-kernel provider explicitly holds `PROS_VFS_PROVIDER_EXEC_TRUST_AUTHORITY` and its callback supplies `local_trusted` evidence from a kernel-authenticated local policy source. Userspace providers are prohibited from holding this capability, and the final VFS admission API repeats the capability check. No production provider advertises this capability; only the synthetic in-kernel test provider used by PR #743/#747 does. FatFs remains UNKNOWN and blocked, and PR #746 deliberately reports UNKNOWN for ProsenjitFS. The VFS strips signature flags; a provider cannot assert cryptographic verification through this callback. Signature-based admission is deliberately disabled for authorization: `pros_file_admission_evaluate_signed()` may verify the mathematics of a signature, but it does not trust the caller-supplied public key and always strips trust/reputation claims before admission. Until a kernel-owned trust-anchor store, authenticated key provisioning, key identity/provenance checks, and a freeze boundary exist, even a valid signature remains UNKNOWN/quarantined. The RFC 8032 test key is test data only and is not a production trust anchor. No `pros_security_exec_admit()` API exists in this codebase; the implemented broker is `vfs_file_admit()` → `pros_file_admission_evaluate()` → `pros_file_admit()`.

The boot self-test still checks early argument rejection, output initialization, and staging-slot non-reservation. PR #740 additionally drives `process_spawn_path_owned()` through a registered test parent and an active in-memory VFS mount. It covers missing path, execute-permission denial before provider reads, providers without snapshot-lock support, providers without authoritative-size support, short read, provider read error, malformed ELF, image-staging allocation failure through the existing one-shot heap fault hook, and provider close failure followed by explicit cleanup retry. Rejected paths verify zero PID/token where applicable, no process lookup result, unchanged owned-process and kernel-thread stack-slot counts, and unchanged mount lifetime references. The close-failure case verifies the extra mount/snapshot ownership remains retained until retry succeeds, then returns to baseline. PR #743 additionally verifies a successful trusted test-provider path through admission, child publication, inherited mount ownership, exit and wait/reap. PR #747 adds scheduler-driven CPL3 execution through the VFS path using the synthetic trusted provider; its exact-head ISO/native BIOS Build/Boot and Security Architecture workflows passed. PR #744 additionally covers directory-as-executable, read-permission denial, provider-open failure, maximum path length, zero-byte image, truncated ELF header, and image size above the 8 MiB staging cap. PR #745 covers stale/inactive parent root-mount rejection and proves that an exact 8 MiB size passes the size guard by injecting failure at the subsequent staging allocation (ENOSPC, not EOVERFLOW). A full successful 8 MiB allocation/read/load remains unverified. Scheduler-driven CPL3 execution through the VFS-backed path is added in PR #747 and passed exact-head ISO/native BIOS Build/Boot and Security Architecture validation.
## Critical close-failure ownership rule

`vfs_file_close()` leaves the VFS handle open and its vnode reference retained when a provider close callback fails. The caller must therefore keep the `struct pros_vfs_file` storage alive and retry cleanup; it is unsafe to put that object on a stack and return after a failed close.

The FatFs provider retains its live `FIL`, writer/snapshot accounting, and provider-private state when `f_close()` fails. The executable staging slot therefore remains allocated and holds its mount reference until close retry succeeds. Successful close releases the provider snapshot lock and only then may the staging slot be recycled.

## Required bounded-read and rollback invariants

- Never allocate from an untrusted file length before checking the 32 MiB ELF maximum and overflow.
- Use a bounded chunk size and verify each returned byte count.
- Reject truncated, extended-during-read, malformed, unsupported, or non-ELF input without publishing a PID-visible child.
- A failed allocation/read/admission/ELF load/thread preparation/queue admission/registry publication must release every resource already acquired, in reverse dependency order.
- If executable-handle close fails, preserve the staging object and all ownership metadata for an explicit retry. Do not discard the vnode or mount reference.
- Keep the parent process and its root-mount reference valid for the entire path lookup/read transaction. Child mount inheritance remains handled by the existing spawn transaction.
- The current process registry, scheduler, and namespace transactions are single-CPU/UP designs. This work must not claim SMP safety.

## Required regression coverage

Add deterministic tests for:

1. [x] [PR #740] Missing path, execute denied before provider read, unsupported snapshot-lock/size callbacks, short read, provider read error, malformed ELF, image-staging allocation failure, and provider close failure with explicit retry. Rejection checks cover PID publication, process/thread slots, mount refs, and snapshot cleanup.
2. Directory-as-executable, inactive mount, invalid path length, denied directory search, and read denied.
3. Zero-byte, truncated, oversized (over 32 MiB), and exact-boundary ELF images.
4. Provider read errors at every chunk boundary and content mutation/extension during the read.
5. [partial] Image-staging allocation failure before the first provider read is covered by PR #740; allocation failure after one or more successful chunks remains pending. [PR #740] covers failure of the initial image-staging allocation; later-chunk failures still require a chunked-read implementation/test.
6. Provider open failure and provider close failure. A failed close must retain a stable retryable staging object and vnode/mount ownership; successful retry must release each reference exactly once.
7. Every rejection leaves no published child, runnable thread, leaked process/thread slot, address space, temporary buffer, vnode reference, or mount reference.
8. A successful trusted path-backed spawn reaches the existing scheduler-driven CPL3 execution/exit/wait/reap regression.

## Public ABI remains a separate slice

Do not add a public spawn syscall as part of the first VFS-loading slice. After the kernel-internal path-backed flow is tested, define a versioned ABI that:

- Copies a bounded executable path and bounded argv/envp vectors from user memory with `copy_from_user()`.
- Rejects null, non-canonical, unmapped, overflowing, unterminated, overlapping, and excessive user ranges before using them.
- Uses kernel-owned copies only; no user pointer is retained by the process or passed to the ELF loader.
- Defines PID/result copy-out behavior so a failed `copy_to_user()` cannot publish an unobservable child or lose its lifecycle handle.
- Defines errors, flags, capability checks, syscall-policy bits, and ABI-version compatibility.

The public `PROCESS_WAIT` syscall is also separate. It must preflight the user exit-code output range before destructive reap and must not reap a child if the final copy-out can fail.

## Implementation order

1. [x] Complete the requested missing-path, permission, malformed-ELF, short-read, image-allocation-failure, close-retry and no-child-publication failure matrix (PR #740). Broader boundary and successful trusted-provider tests remain follow-up work.
2. Add equivalent snapshot-lock and authoritative-size support to ProsenjitFS/native providers, with provider-specific tests.
3. Reconcile the current 8 MiB staging limit with a future page-backed or otherwise bounded staging allocator before raising it toward the ELF loader's 32 MiB limit.
4. Only after those tests, design and implement public `PROCESS_SPAWN` and `PROCESS_WAIT` syscall ABIs with complete user-pointer copy-in/copy-out validation.
5. Run exact-head warnings-as-errors build, ISO QEMU, native BIOS QEMU, and Security Architecture workflows. Do not merge this stack.

