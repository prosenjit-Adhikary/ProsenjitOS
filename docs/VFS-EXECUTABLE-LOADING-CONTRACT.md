# VFS-Backed Native Executable Loading Contract

Status: implementation contract only. This document does not claim that a VFS-backed process launcher or public spawn syscall exists.

Base implementation reviewed: PR #732 exact head `cf2095f79aebd9267fe50a19727d84c7e4e206a9`.

## Existing primitives confirmed in source

The current VFS already provides the building blocks below; do not duplicate them:

- `vfs_path_lookup()` performs bounded path traversal and checks search/execute permission on the root and traversed directories using the current process credentials.
- `vfs_file_open()` resolves a path, requires a regular file, checks requested read permission, retains the resulting vnode for the open handle, and invokes the provider's open callback.
- `vfs_file_read()` supports bounded reads through 32-bit or 64-bit provider offsets and returns an explicit byte count.
- `vfs_vnode_authorize()` can check execute permission against authoritative provider metadata.
- `process_spawn()` inherits and retains the parent's root mount, applies the parent's capability/syscall restrictions, and publishes only after image/thread preparation.
- `process_spawn_owned()` supplies kernel-owned process/thread descriptors and uses the transactional spawn/rollback path.
- `copy_from_user()` and `copy_to_user()` validate the complete user range before the fault-recovering copy.

Relevant source: `kernel/vfs.c`, `kernel/include/vfs.h`, `kernel/process.c`, `kernel/include/process.h`, `kernel/elf_loader.c`, and `kernel/usercopy.c`.

## Required kernel-internal path-backed spawn flow

1. Require an active parent process, its retained `root_mount`, and the parent's execute capability. The path operation must execute in the parent's credential context; it must not silently use kernel/root credentials.
2. Open the path read-only through `vfs_file_open(parent->root_mount, path, PROS_VFS_O_READ, &file)`. This enforces directory search and file read access using the current process identity.
3. Require `file.vnode` to be an initialized regular file on the expected active mount.
4. Separately require `vfs_vnode_authorize(file.vnode, &file.auth, PROS_VFS_ACCESS_EXECUTE)`. Read permission alone must never authorize execution.
5. Enforce the ELF loader's current maximum image size (32 MiB) before allocating or reading. Reject zero-length, oversized, and arithmetic-overflow sizes.
6. Read the exact bounded image using fixed-size chunks. Every successful call must report no more bytes than requested. A short read before the snapshotted size, provider error, or unexpected trailing byte rejects the image.
7. The VFS must provide a stable executable-content view for the complete read. A retained vnode prevents object reclamation but does not, by itself, prove that another writable handle cannot modify the inode during loading. Add an explicit deny-write/content-generation or immutable snapshot contract before claiming race-free executable admission.
8. Validate/admit the completed image using the existing ELF validation and security admission path, then pass the kernel-owned buffer to `process_spawn_owned()`.
9. Release the temporary image buffer and executable-file handle on every path before returning. No child is published if file close or any earlier stage fails.

## Critical close-failure ownership rule

`vfs_file_close()` leaves the VFS handle open and its vnode reference retained when a provider close callback fails. The caller must therefore keep the `struct pros_vfs_file` storage alive and retry cleanup; it is unsafe to put that object on a stack and return after a failed close.

The FatFs provider can return a transient busy/error result from its close callback, and its close path deliberately preserves the open-file object when `f_close()` fails. The executable loader must consequently use kernel-owned, stable staging storage (or a VFS-owned deferred-close mechanism) for the open handle. A failed close must remain visible and retryable; it must not be hidden by freeing the staging slot or reporting an ordinary spawn failure with leaked VFS ownership.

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

1. Add a kernel-owned executable staging-slot lifecycle with retryable close ownership.
2. Add the internal VFS path -> read/execute authorization -> bounded snapshot read -> existing transactional spawn adapter.
3. Add provider-level deny-write/content-generation semantics or an equivalent immutable read snapshot.
4. Add path-backed spawn and close/read/allocation failure-injection regressions.
5. Only then design and implement public `PROCESS_SPAWN` and `PROCESS_WAIT` syscall ABIs.
6. Run exact-head warnings-as-errors build, ISO QEMU, native BIOS QEMU, and Security Architecture workflows. Do not merge this stack.

