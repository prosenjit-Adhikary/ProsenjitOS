# ProsenjitOS native package manager

**Status:** core implemented and host-tested. **Not yet running inside ProsenjitOS:**
the public syscall ABI has no file or process calls, so there is no OS adapter,
no boot/QEMU test and no application launch.

## Layout

| Path | Role |
|---|---|
| `user/pkg/` | freestanding core: parser, trust, transactions (no libc, no heap) |
| `tools/pxpkg.c` | Linux host CLI and reference filesystem adapter |
| `scripts/pxpkg_build.py` | key generation and signed package builder |
| `tests/pkg_test.c`, `scripts/test_pkg.sh` | host tests |

Crypto is the existing kernel SHA-256 and Ed25519 verifier, compiled in unchanged.

## Use (Linux host)

    bash scripts/test_pkg.sh                      # builds build/pkg-test/pxpkg
    python3 scripts/pxpkg_build.py keygen --key release.pem
    python3 scripts/pxpkg_build.py build --id com.prosenjit.demo --name Demo \
        --publisher Prosenjit --version 1.0.0 --binary demo.elf \
        --key release.pem --output demo.pxapp
    mkdir -p pkgroot
    build/pkg-test/pxpkg --root pkgroot --key PUBHEX:com.prosenjit. install demo.pxapp

Never commit `release.pem`.

## Security model

- Default deny: a package needs an Ed25519 signature over the exact manifest
  bytes, from a key in the OS-supplied policy, inside that key's id namespace.
- Unsigned packages need an explicit developer-mode policy and cannot replace a signed one.
- An update cannot lower the version, change the signing key, or add permissions
  without `PROS_PKG_ALLOW_NEW_PERMISSIONS`.
- No install scripts, links, devices or hidden files. Paths are allow-listed.
- `pros_pkg_resolve_entry` re-checks trust and every file before returning a path.
- Requested permissions are recorded in the manifest; they are never granted here.

## Transactions

Versions live in immutable `store/<id>@<full-64-hex-SHA256>/` directories; all
32 digest bytes participate in identity and reference comparisons. The exact
manifest bytes are stored as `.manifest`; signed packages also persist the
64-byte publisher signature as `.signature`. Every `verify`, `rollback`, and
`resolve_entry` re-checks the signature against the currently supplied OS trust
key and the exact stored manifest bytes, then hashes every installed payload
file. An unsigned development install has no `.signature` and is re-admitted
only while the explicit developer policy remains enabled.

Renaming `db.tmp` to `db` is the only commit point. `pending` is a versioned,
checksummed recovery journal; it lists directories to collect if the database
does not reference them. A damaged journal or an orphan with an invalid
manifest is preserved and reported as corruption instead of being silently
deleted. Every operation runs recovery first, and one previous version is kept
for rollback.

An I/O error reported at the commit point can mean the change was applied:
check with `list` after `PROS_PKG_EIO`.

## Limits and what is not protected

- 256 files per package, 32 dependencies, 32 trust keys, 64 installed packages,
  and a 128 MiB archive/payload-image limit. This is a stricter profile than
  the 4096-entry proposal in the `.pxapp` draft.
- The whole package image is held in memory. The caller-provided scratch buffer
  must be at least as large as the largest individual installed payload file;
  packages that exceed it are rejected before any store writes.
- The current filesystem-path buffer allows a package-store root up to 103
  bytes, including a conventional absolute path.
- The database digest detects corruption, not an attacker who can write `<root>`.
- Removing a package forgets its version, so an older one can be installed later.
- Reinstalling the current version does not repair files: roll back, or remove and install.
- No repository download, no automatic dependency resolution, no trust-key
  distribution, no signed revocation list, no application-data removal.
- Crash tests assume that the filesystem keeps writes in order once `sync`
  returns and that `rename` is atomic. ProsenjitFS must be shown to do both.

## Remaining gates for OS integration

1. Userspace file syscalls and a `struct pros_pkg_fs` adapter over them, with
   no-follow path resolution, regular-file checks, exclusive locking, durable
   sync, and atomic same-filesystem rename.
2. Protected package root and a service identity as its only writer.
3. A production trust anchor supplied by the OS.
4. Native application loader integration that verifies the bytes it loads.
5. Permission broker and DML registration.
6. QEMU test of install, launch, update, power loss, rollback and uninstall.
