# Native execution manifest v3 migration

## Compatibility decision

The 160-byte execution-trust manifest v2 contract documented by PR #1015 remains frozen. The expanded 192-byte layout introduced by PR #1038 is not wire-compatible with that contract and must not reuse its version number.

The shared expanded format is therefore version 3:
- Fixed total length: 192 bytes.
- Canonical signed prefix: 128 bytes.
- Ed25519 signature: bytes 128–191.
- Purpose-separated domains: `ProsenjitOS:execution-manifest:v3:INIT_IMAGE`, `NATIVE_APP`, `DRIVER`, and `PACKAGE`.
- Artifact identity and requested held-capability/syscall masks remain part of the signed prefix.
- The parser must reject v2-sized/unknown-version inputs rather than silently reinterpret them.

## Scope of this migration checkpoint

This branch updates the shared INIT_IMAGE parser version, purpose-separated signature domains, offline signer, host signing tests, and rootfs format documentation to v3. It is stacked on #1038 so the original PR remains unchanged.

This checkpoint does not yet complete the NATIVE_APP integration from #1048. The app loader still needs to call the shared `pros_init_manifest_parse`, `pros_init_manifest_verify`, and purpose-bound one-shot `pros_init_authorization_consume` path, with the shared trust-store/artifact policy. Parallel `pros_app_manifest_parse` and app-specific authorization registries must be removed only after their process-lifecycle guarantees are preserved in the shared path.

## Required gates before acceptance

- Host golden vectors for every supported purpose and strict version/length confusion rejection.
- Purpose cross-signature rejection and unknown/reserved authority-bit rejection.
- Artifact/key/purpose/release-floor/capability/syscall policy tests.
- Wrong-process, wrong-purpose, replay, source mutation, immutable snapshot, and rollback cleanup tests for staged native app spawn.
- Kernel build and production-selector-off link.
- BIOS, UEFI 2/4/8-vCPU, and repeated SMP 50/50 acceptance without required-test skips.

Production NATIVE_APP trust remains fail-closed until an independently reviewed public key and artifact policy are provisioned. No private key is stored in the repository.
