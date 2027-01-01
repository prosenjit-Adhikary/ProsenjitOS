# ProsenjitOS native package manager

**Core status:** implemented and verified by the repository's package-manager CI.
**Native OS integration status:** in progress; this code is not yet a boot-integrated
package service and must not be described as a complete end-user package manager.

## Layout

| Path | Role |
|---|---|
| `user/pkg/` | freestanding core: archive/manifest parser, trust checks, immutable versions, install/rollback/remove/recovery |
| `tools/pxpkg.c` | Linux host CLI and reference filesystem adapter |
| `scripts/pxpkg_build.py` | Ed25519 key generation and signed package builder |
| `tests/pkg_test.c`, `scripts/test_pkg.sh` | host tests, fault injection, sanitizers and CLI smoke checks |

The package core uses the existing kernel SHA-256 and Ed25519 verifier sources.
The native package core is freestanding C11; filesystem access and memory are supplied
through explicit caller-owned interfaces.

## Build and test (Linux host)

```sh
bash scripts/test_pkg.sh
python3 scripts/pxpkg_build.py keygen --key release.pem
python3 scripts/pxpkg_build.py build --id com.prosenjit.demo --name Demo \
    --publisher Prosenjit --version 1.0.0 --binary demo.elf \
    --key release.pem --output demo.pxapp
mkdir -p pkgroot
build/pkg-test/pxpkg --root pkgroot --key PUBHEX:com.prosenjit. install demo.pxapp
```

Never commit a private release key.

## Security model

- Default deny: a package needs an Ed25519 signature over the exact manifest
  bytes, from a key in the OS-supplied policy and inside that key's package-ID namespace.
- Unsigned packages need an explicit developer-mode policy and cannot replace a signed one.
- An update cannot lower the version, change the signing key, or add permissions
  without `PROS_PKG_ALLOW_NEW_PERMISSIONS`.
- No install scripts, links, devices or hidden files. Payload paths are allow-listed.
- `pros_pkg_resolve_entry` re-checks trust and every payload file before returning a path.
- Requested permissions are recorded in the manifest; the package core never grants them.

## Transaction and recovery model

Versions live in immutable `store/<id>@<full-64-hex-SHA256>/` directories; all
32 digest bytes participate in identity and reference comparisons. The exact
manifest bytes are stored as `.manifest`; signed packages persist the 64-byte
publisher signature as `.signature`. Every `verify`, `rollback`, and
`resolve_entry` re-checks the signature against the currently supplied OS trust key
and exact manifest bytes, then hashes every installed payload file.

Renaming `db.tmp` to `db` is the transaction commit point. `pending` is a
versioned, checksummed recovery journal. Damaged journals and invalid orphans are
preserved and reported as corruption rather than silently deleted. Operations run
recovery first, and one previous version is retained for rollback.

An I/O error reported at the commit point can mean the change was applied; callers
must inspect the resulting installed list/state after `PROS_PKG_EIO`.

## Verified CI evidence

On 2027-01-01, GitHub Actions run
[53113141517](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/53113141517)
completed successfully. It reconstructed the hardened source archive and verified
SHA-256 `404d1dfaac6dea9d251aff488661f9fbece1e936f7f3424acc0c3b2c7ab3cab0`,
imported the tracked source files, and passed the strict host/kernel-crypto,
fault-injection and CLI test step. The imported source commit tested by that run was
`7e8e75ae05da2523f45947d65de7ffdb5a9d2951`.

This is host-side verification only. It is not QEMU, boot-time, multi-process,
or native application-loader evidence.

## Limits and remaining native integration gates

- 256 files per package, 32 dependencies, 32 trust keys, 64 installed packages,
  and a 128 MiB archive/payload-image limit.
- The whole package image is held in memory. The caller-provided scratch buffer
  must hold the largest individual installed payload; larger files are rejected
  before store writes.
- The current filesystem-path buffer allows a package-store root up to 103 bytes.
- The database digest detects corruption, not an attacker who can write the package root.
- Removing a package forgets its version, so an older version could later be installed.
- Reinstalling the current version does not repair damaged files: rollback or remove and reinstall.
- Dependency metadata is validated, but there is no network repository or automatic
  dependency solver/download workflow.
- There is no trust-key distribution or signed revocation-list service.

Native OS work remains:
1. Add userspace file syscalls and a `struct pros_pkg_fs` adapter using no-follow
   path resolution, regular-file checks, exclusive locking, durable sync, and
   atomic same-filesystem rename.
2. Protect the package root and restrict writes to a package-management service identity.
3. Supply production publisher trust and revocation policy from an OS-owned trust anchor.
4. Connect the verified entry point to the native application loader so it executes
   exactly the bytes that were checked.
5. Integrate permission requests with the permission broker and DML registration.
6. Add QEMU tests for install, launch, update, power-loss recovery, rollback and uninstall.

Do not enable this as a production package service until those native integration
gates and runtime tests pass.
