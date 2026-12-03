# VFS-Backed Native Executable Loading Contract

Status: partial kernel-internal implementation exists in PR #736. This is not a public spawn syscall, and path-backed spawn end-to-end regression coverage is still pending.

Base implementation reviewed: PR #732 exact head `cf2095f79aebd9267fe50a19727d84c7e4e206a9`.

## Existing primitives confirmed in source

The current VFS already provides the building blocks below; do not duplicate them:

- `vfs_path_lookup()` performs bounded path traversal and checks search/execute permission on the root and traversed directories using the current process credentials.
- `vfs_file_open()` resolves a path, requires a regular file, checks requested read permission, retains the resulting vnode for the open handle, and invokes the provider's open callback.
- `vfs_file_read()` supports bounded reads through 32-bit or 64-bit provider offsets and returns an explicit byte count.
- `vfs_file_get_size()` obtains authoritative size from the open provider handle.
- `vfs_file_snapshot_lock()` requests provider-specific stable-read admission and fails closed when unsupported.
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
7. Close the VFS handle before process publication. Successful close must release the snapshot lock. Failed close preserves the stable slot and mount reference; the caller receives a cleanup token and must retry with `process_spawn_path_retry_cleanup()`.
8. Only after successful close and a final parent/root-mount consistency check call `process_spawn_owned()`. The existing transactional spawn path inherits the same root mount and publishes the child only after ELF/thread preparation and queue/registry admission succeed.

The current kernel heap virtual budget is 16 MiB, so this slice deliberately caps executable staging at 8 MiB rather than claiming the ELF loader's broader 32 MiB input bound. Allocation failure is handled without publishing a child. Two kernel-owned staging slots are available; slots with pending close retries remain occupied.

At present, FatFs implements both snapshot locking and authoritative size queries. Other providers without both callbacks fail closed. ProsenjitFS/native-provider support is not yet implemented.

**Security-admission gap:** the current adapter does not yet retrieve trusted file-security metadata from the provider or submit the completed image through `pros_security_exec_admit()`. POSIX execute permission is not a substitute for executable trust/admission. This is a mandatory security gate; the current path-spawn slice must not be treated as a safe/complete user-facing executable launcher until that boundary is implemented and tested.

The current boot self-test checks early argument rejection, output initialization, and that invalid calls do not reserve a staging slot. It does not execute a real VFS-backed spawn. Build/Boot and Security Architecture passed at the previously validated exact head `db82d8bd1acb32f6079d069d9fd92d5f22a2748a`; follow-up commits add the argument/slot self-test and remove an outer IRQ guard around the spawn adapter, and are awaiting their own exact-head workflow results. Missing-path, permission, malformed-image, short-read, allocation-failure, close-retry, and no-publication integration tests remain required.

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

1. Missing path, directory-as-executable, inactive mount, invalid path length, and denied directory search.
2. Read denied, execute denied, and execute allowed but malformed ELF.
3. Zero-byte, truncated, oversized (over 32 MiB), and exact-boundary ELF images.
4. Short reads, provider read errors at every chunk boundary, and content mutation/extension during the read.
5. Allocation failure before the first read and after one or more successful chunks.
6. Provider open failure and provider close failure. A failed close must retain a stable retryable staging object and vnode/mount ownership; successful retry must release each reference exactly once.
7. Every rejection leaves no published child, runnable thread, leaked process/thread slot, address space, temporary buffer, vnode reference, or mount reference.
8. A successful path-backed spawn reaches the existing scheduler-driven CPL3 execution/exit/wait/reap regression.

## Public ABI remains a separate slice

Do not add a public spawn syscall as part of the first VFS-loading slice. After the kernel-internal path-backed flow is tested, define a versioned ABI that:

- Copies a bounded executable path and bounded argv/envp vectors from user memory with `copy_from_user()`.
- Rejects null, non-canonical, unmapped, overflowing, unterminated, overlapping, and excessive user ranges before using them.
- Uses kernel-owned copies only; no user pointer is retained by the process or passed to the ELF loader.
- Defines PID/result copy-out behavior so a failed `copy_to_user()` cannot publish an unobservable child or lose its lifecycle handle.
- Defines errors, flags, capability checks, syscall-policy bits, and ABI-version compatibility.

The public `PROCESS_WAIT` syscall is also separate. It must preflight the user exit-code output range before destructive reap and must not reap a child if the final copy-out can fail.

## Implementation order

1. Complete path-backed spawn and close/read/allocation failure-injection regressions; verify no child or runnable thread is published on any rejection.
2. Add equivalent snapshot-lock and authoritative-size support to ProsenjitFS/native providers, with provider-specific tests.
3. Reconcile the current 8 MiB staging limit with a future page-backed or otherwise bounded staging allocator before raising it toward the ELF loader's 32 MiB limit.
4. Only after those tests, design and implement public `PROCESS_SPAWN` and `PROCESS_WAIT` syscall ABIs with complete user-pointer copy-in/copy-out validation.
5. Run exact-head warnings-as-errors build, ISO QEMU, native BIOS QEMU, and Security Architecture workflows. Do not merge this stack.

