# Build scripts

## Offline /init manifest signing

The create_init_manifest.py tool creates the fixed 160-byte v1 manifest
consumed by kernel/init_manifest.c. It signs the exact image length and
SHA-256 digest using Ed25519 and the kernel's domain-separated message format.

Generate and retain the Ed25519 private key offline. The tool reads the
owner-controlled PEM key directly through OpenSSL; it never copies private-key
material into the repository or output manifest. Do not commit the key or use
it in CI. The tool derives the public key, verifies its signature locally,
and prints only the raw public key and key ID for a separate owner-reviewed
kernel trust-store provisioning change.

Example, run only on the owner's offline signing machine:

    python3 scripts/create_init_manifest.py --image path/to/init.elf \
      --private-key /offline/keys/prosenjitos-init-ed25519.pem \
      --key-id 00112233445566778899aabbccddeeff \
      --release-sequence 1 --abi-major 1 --abi-minor 0 \
      --output init.manifest

The key ID is exactly 16 nonzero bytes as 32 hexadecimal characters.
Release sequence and ABI major must be nonzero. Existing output is not
overwritten unless --force is supplied. OpenSSL 1.1.1+ with Ed25519 support
is required.

Run host regression tests with:

    python3 tests/test_create_init_manifest.py

This utility does not provision the kernel trust store or enable /init.
Production boot remains fail-closed until the owner separately reviews and
provisions the matching public key and key ID into the immutable kernel trust
store.
