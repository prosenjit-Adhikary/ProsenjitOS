# Native .pxapp archive streaming: implementation contract

Status: design contract only. This document does not claim archive streaming is implemented.

## Existing boundary

At the current package-manager head, installed payload verification can use `read_open/read_next/read_close` with a fixed 64 KiB workspace. Incoming installation still uses:

- `pros_pkg_install(manager, const uint8_t *image, uint64_t length, flags)`
- `pkg_tar_next(image, length, &offset, &member)`
- `pros_pkg_fs.write(ctx, path, data, length, executable)`

Consequently the complete archive must still be resident and each member is passed to the store as a contiguous span. Adding only an archive reader would not bound peak memory: the staging writer must be streamed too.

## Required interfaces

Introduce a separate archive-source handle; do not overload `pros_pkg_stream`, whose current contract is for installed files.

The source contract must provide:

- open exactly once and pin the opened file identity;
- immutable total length captured at open;
- seek to an absolute offset, including offsets above 4 GiB;
- read at most the requested bounded length, allowing short positive reads;
- treat zero progress before the captured end as I/O failure;
- close exactly once on every exit path.

The package filesystem staging contract must provide:

- `write_open(path, expected_size, executable, handle)` creating/truncating only the transaction's new version path;
- `write_next(handle, bytes, length)` accepting bounded writes and reporting exact progress;
- `write_close(handle)` closing the file without claiming durability;
- existing `sync()` as the durability barrier.

Do not silently fall back to a whole-file allocation when stream callbacks are absent on the kernel service path. Host compatibility adapters may remain only if their tests clearly identify that they are not bounded-memory tests.

## Parser and verification sequence

1. Validate source length and all offset arithmetic with subtraction-based bounds checks. Every TAR header is exactly 512 bytes and must be read completely, even when the source returns short positive reads.
2. Preserve the current strict USTAR policy: checksum, magic/version, regular files only, mode restrictions, name canonicalization, octal size, two zero end blocks, and zero-only trailing padding. Reject PAX/GNU extensions unless a separately versioned format explicitly defines them.
3. First pass: locate exactly one manifest and checksum, at most one signature; bound manifest allocation by `PROS_PKG_MANIFEST_MAX`; hash manifest incrementally; validate checksum, canonical manifest, signing key scope/revocation and Ed25519 signature.
4. Second pass: compare every non-metadata member against the signed manifest inventory; reject unknown, duplicate, missing, size-mismatched or path-conflicting entries. Hash each payload incrementally.
5. Stream each payload into its unique pending version directory while hashing the exact bytes sent to staging. Compare final digest and byte count with the signed inventory before allowing commit.
6. Sync staged files and metadata before writing the database commit point. Any source read error, short/zero progress, write error, size mismatch, digest mismatch, sync failure or close failure must leave the old database generation authoritative and invoke existing recovery/rollback logic.
7. Re-read or independently verify staged files before database commit if the filesystem API cannot guarantee that successful writes correspond exactly to persisted bytes.

## TOCTOU and handle lifetime

The two-pass design must not assume that an open vnode makes file contents immutable. A privileged writer may modify the same inode between passes. The second-pass digest must therefore be checked against the signed manifest while the bytes are copied to staging, and commit must be withheld until all streamed payloads have passed. If the source can mutate during a single pass, the staged digest still detects divergence from the signed manifest. Never trust a digest computed only during the first pass.

The source handle must remain pinned across both passes and be closed on all error paths. The VFS file operation gate serializes operations on one handle, but it does not promise arbitrary close-vs-free safety; the package service must own the handle storage until all calls return.

## Format-size boundary

The current v1 USTAR octal size field limits a member to just under 8 GiB. Keep rejecting larger members explicitly. Supporting larger files requires a versioned format extension and matching kernel/host parser tests; do not accept PAX records implicitly or truncate sizes.

## Required regression matrix

- Header split across multiple short reads; payload split across irregular short reads.
- EOF at every byte boundary of a header, payload, padding, end markers and trailing padding.
- Zero-progress before captured source length; source read error; seek failure; close failure.
- Header checksum/magic/type/mode/name violations; malformed octal; arithmetic overflow; member size beyond source length.
- Missing/duplicate manifest, checksum and signature; duplicate payload; unknown payload; missing inventory entry; path prefix collision.
- Manifest/checksum/signature tampering and wrong/revoked/out-of-scope publisher key.
- Payload mutation between pass one and pass two, and mutation during pass two.
- Short/zero-progress staging writes, write error, close error, sync error and simulated crash before/after database commit.
- 100 MiB and multi-GiB sparse/stream fixtures without memory proportional to archive or payload size.
- Exact rollback assertion: previous package version remains verifiable and launchable after every pre-commit failure.
- Run strict host package tests, sanitizer/fuzz parser tests where supported, Security Architecture, Build/Boot and all exact-head required CI gates. No skipped gate is to be reported as passed.

## Separate follow-up

The native executable handoff currently returns a caller-owned contiguous executable snapshot. File-backed/page-backed ELF loading is a distinct loader change and must preserve NATIVE_APP v2 signature, artifact identity, ABI and one-shot execution authorization checks. Do not combine it with archive parser work by weakening those checks.
