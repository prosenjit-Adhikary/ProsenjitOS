# Native Init Trust Chain

Status: design contract for Native v1.0. This document does not enable executable
loading. Until every required stage below is implemented and validated, the
kernel must keep `/init` quarantined and must not transfer control to it.

## Security objective

The kernel may execute an init image only when all of the following are true:

1. The image bytes are read from the validated read-only initramfs.
2. A bounded, canonical manifest binds the exact image digest, size, ABI, and
   release identity.
3. The manifest signature verifies using an authorized, kernel-owned trust
   anchor—not a public key supplied by the manifest or caller.
4. The signer/key is enabled for the requested purpose and is not revoked.
5. The release version satisfies the anti-rollback policy.
6. ELF validation and memory-layout checks succeed.
7. The resulting process is created with the minimum bootstrap capabilities.

A valid Ed25519 signature proves possession of a private key. It does not, by
itself, prove that the key is authorized to sign ProsenjitOS init images.

## Trust boundaries

- The bootloader and its module metadata are untrusted inputs until checked.
- The CPIO archive is untrusted data even when its physical pages are mapped
  read-only. Read-only mapping prevents mutation; it does not authenticate data.
- Manifest fields, key identifiers, signatures, lengths, and offsets are
  untrusted until parsed and validated.
- The manifest must never nominate its own trust anchor.
- Caller-supplied `signature_valid`, `local_trusted`, provenance, or
  reputation flags are not cryptographic authority.
- Kernel-owned trust policy is the only source of signer authorization.

## Manifest format requirements

The first implementation should use a fixed, versioned binary format with:

- fixed magic and format version;
- fixed algorithm identifier (Ed25519 only initially);
- bounded total manifest length;
- bounded key identifier;
- exact image byte length;
- SHA-256 digest of the complete image;
- ABI/version fields and monotonic release sequence;
- signature over a domain-separated canonical byte sequence.

Do not sign an in-memory C structure. Define byte offsets, byte order, reserved
fields, and canonical serialization explicitly. Reject unknown versions,
algorithms, non-zero reserved bytes, duplicate fields, trailing bytes, integer
overflow, zero/oversized image length, and mismatched image digest.

The signature input must include a fixed domain tag such as
`ProsenjitOS:init-manifest:v1\0` followed by the canonical manifest bytes
excluding the signature field. This prevents a signature for another object
type or protocol from being replayed as an init manifest.



### v1 wire layout (implemented parser contract)

The v1 manifest is exactly 160 bytes. Every integer is little-endian; there
are no optional fields, variable-length sections, or extensions in v1.

| Offset | Size | Field | Required value / meaning |
|---:|---:|---|---|
| 0 | 8 | Magic | ASCII `PROSINIT` |
| 8 | 2 | Format version | 1 |
| 10 | 2 | Header size | 160 |
| 12 | 4 | Total size | 160 |
| 16 | 2 | Signature algorithm | 1 = Ed25519 |
| 18 | 2 | Flags | 0 |
| 20 | 8 | Image size | 1 through 64 MiB |
| 28 | 4 | ABI major | Non-zero |
| 32 | 4 | ABI minor | Numeric minor version |
| 36 | 8 | Release sequence | Non-zero monotonic release identity |
| 44 | 16 | Key ID | Fixed-width, not all zero |
| 60 | 32 | Image SHA-256 | Digest of the complete image |
| 92 | 4 | Reserved | All zero |
| 96 | 64 | Ed25519 signature | Signature over the domain-separated bytes below |

The signed message is the exact byte sequence
`"ProsenjitOS:init-manifest:v1" || 0x00 || manifest[0..95]`.
The NUL byte is included. The signature field is excluded. The parser rejects
any length other than 160 bytes, unknown version/algorithm, non-zero flags or
reserved bytes, zero/oversized image length, zero ABI major/release sequence,
and an all-zero key ID. It does not verify the signature or authorize the key.

The host adversarial test covers every truncated length, trailing data,
invalid magic/version/length/algorithm, reserved fields, image bounds,
identity fields, key ID, output-buffer bounds, and image digest mismatch.

## Trust anchor policy

The trust store must be compiled into a kernel-owned read-only section for the
initial implementation. Each entry needs a stable key ID, Ed25519 public key,
permitted purpose, enabled/revoked state, and validity/release policy.

- No trust key may be loaded from the initramfs or supplied by a userspace
  caller.
- No development/test key may be enabled in a production build.
- A build with no configured production key must remain fail-closed.
- Key rotation requires an update signed by an already trusted key or a
  separately documented physical recovery procedure.
- Revocation and rollback state must survive reboot before they can be treated
  as production controls. Until durable protected storage exists, anti-rollback
  must be described as unavailable rather than simulated with volatile RAM.

The project owner must provision and protect the production signing private
key outside the repository and CI logs. The repository contains public
verification material only.

## Admission API boundary

Keep generic metadata admission separate from cryptographic admission.

- Generic file metadata may report format validity and non-authoritative
  reputation, but it must not create VERIFIED trust from caller-provided
  signature flags.
- Any local allow decision must originate from a kernel-owned policy decision
  after validating the caller's authority and the requested purpose. A plain
  `local_trusted=1` bit from an arbitrary metadata producer is not sufficient.
- The signed-init path should return a typed, opaque verification result that
  can only be constructed by the trust module after manifest, key-purpose,
  revocation, digest, and signature checks.
- The ELF loader must accept that typed result (or an equivalent kernel-private
  authorization token), not caller-supplied metadata.
- The authorization token must be bound to the exact image digest and length
  and consumed once for the intended process creation. The caller must keep
  the image buffer allocated and immutable until the token is consumed or
  cleared. The registry pins the target process while the token is outstanding;
  successful consumption transfers that reference to the authorized ELF-loader
  wrapper, which releases it only after the load operation returns.

## Required validation before enabling /init

1. Parser unit tests: valid manifest, truncated header/body, oversized lengths,
   integer overflow, unknown version/algorithm, non-zero reserved bytes,
   duplicate/extra data, and trailing bytes.
2. Cryptographic tests: RFC 8032 known-answer vectors, changed image byte,
   changed manifest field, wrong key, malformed/non-canonical signature,
   small-order points, and domain-separation mismatch.
3. Trust-policy tests: unknown key, wrong purpose, revoked key, disabled key,
   valid signature from an untrusted key, and no-key production build.
4. Rollback tests once a durable protected counter/store exists.
5. Integration tests proving the init image digest matches the signed
   manifest and that no alternate path can call the ELF loader without the
   kernel-private authorization result.
6. QEMU tests proving invalid, unsigned, unknown-key, revoked, and modified
   images remain quarantined and never reach CPL3.
7. Positive QEMU test only after a real project-owned production public key
   has been provisioned and the corresponding private key is held securely
   outside source control.

## Implementation sequence

1. Define the fixed manifest wire format and parser contract.
2. Implement bounded parser and canonical serialization tests.
3. Implement kernel-owned trust-anchor lookup with an empty production key
   configuration remaining fail-closed.
4. Implement typed verification result and purpose/revocation checks.
5. Bind image digest, length, ABI, and release sequence to the authorization.
6. Integrate with init admission without changing the current fail-closed
   behavior.
7. Add negative integration tests first; only then provision a real project
   key and add the positive signed-init test.
8. Implement durable rollback/revocation storage before claiming those
   protections are production-ready.

## Current implementation status

- Ed25519 mathematical verification exists and has a known-answer self-test.
- Signed admission accepts caller-supplied public key material but deliberately
  does not treat that key as an authorized signer.
- The init loader discards caller trust metadata and quarantines `/init`.
- A bounded fixed-width v1 manifest parser, image-digest binding helper, and
  domain-separated signature-message builder now exist and are built/tested.
  `pros_init_manifest_verify()` additionally checks the complete image digest,
  resolves a purpose-authorized key from the kernel trust store, and verifies
  the Ed25519 signature. Parsing alone remains non-authoritative.
- A kernel-owned trust-store lookup API now exists with purpose, enabled, and
  revoked-state handling. Its production table contains zero keys and a
  sentinel only; unknown IDs fail closed. No production trust anchor is
  provisioned.
- `pros_init_manifest_verify()` reparses canonical bytes, checks the full image
  digest and size, resolves the key only from the kernel trust store, and runs
  domain-separated Ed25519 verification. Host tests cover digest mismatch and
  the empty-keyring UNKNOWN result; no production key is provisioned.
- `pros_init_manifest_authorize()` issues an opaque registry-backed handle
  only after successful verification. The registry binds it to the exact target process, image pointer, length,
  digest, ABI and release sequence; consuming it removes the registry entry,
  so copied handles cannot replay or be redirected to another process. The registry also retains the target process object until consumption or explicit handle clearing, preventing process storage from being reclaimed and reused while an authorization is outstanding. The init-specific ELF
  loader wrapper consumes the handle before loading and rejects absent,
  replayed, mismatched, or modified-image handles. Only READY/RUNNING,
  non-quarantined processes may acquire an authorization reference or cross
  the execution-admission boundary. `pros_init_load()` now uses this wrapper
  rather than the generic loader.
- The boot initramfs fixture now carries a minimal ELF64 `/init` and a
  structurally valid `/init.manifest` whose digest matches but whose key ID is
  intentionally absent from the production trust store. The VFS self-test
  reads both files through the mounted read-only provider, validates the ELF
  and digest, and asserts the verifier returns UNKNOWN before any execution is
  attempted. A second end-to-end VFS self-test calls `pros_init_load()` with
  deliberately forged positive caller metadata and proves that the unknown-key
  image is quarantined while its user entry and stack remain unpublished.
- `pros_init_load()` now requires the exact 160-byte `/init.manifest`, parses
  it, checks the complete image digest, and verifies the signer against the
  kernel-owned trust store. Missing/malformed manifests and all verification
  failures take the existing quarantine path. Only a trust-store-verified
  manifest can construct the internal VERIFIED/ALLOW admission record and
  issue the one-shot process/image-bound authorization token.
- The production key store remains empty, so the fixture's unknown-key image
  is quarantined and no init image executes. Generic ELF loading remains for
  non-init kernel-controlled paths. Durable revocation storage and a durable
  anti-rollback counter remain unavailable.
- Therefore `/init` must remain non-executable. This is intentional fail-closed
  behavior, not a missing check to bypass.


### Owner-operated production key provisioning (offline)

This procedure is deliberately performed by the project owner on a trusted,
offline machine. Do not generate the production private key in GitHub Actions,
ChatGPT, a shared workstation, or this repository. Do not upload, paste, or
commit the private key. Back it up offline under the owner's recovery policy.

1. Create a private working directory and a new Ed25519 key without
overwriting an existing file:

   ```sh
   umask 077
   mkdir -m 700 prosenjitos-init-key
   cd prosenjitos-init-key
   test ! -e init-ed25519-private.pem
   openssl genpkey -algorithm ED25519 -out init-ed25519-private.pem
   chmod 600 init-ed25519-private.pem
   ```

2. Export only the public key, derive the stable key ID as the first 16 bytes
of SHA-256 over the raw 32-byte Ed25519 public key, and print the exact
kernel initializer. This command does not read or print private-key bytes:

   ```sh
   openssl pkey -in init-ed25519-private.pem -pubout -outform DER -out init-ed25519-public.der
   python3 - <<'PY'
   import hashlib
   from pathlib import Path
   der = Path("init-ed25519-public.der").read_bytes()
   prefix = bytes.fromhex("302a300506032b6570032100")
   if len(der) != len(prefix) + 32 or not der.startswith(prefix):
       raise SystemExit("Not a valid Ed25519 SubjectPublicKeyInfo")
   public = der[len(prefix):]
   key_id = hashlib.sha256(public).digest()[:16]
   print("Key ID:", key_id.hex())
   print("Public key:", public.hex())
   print("C key ID: {" + ", ".join("0x%02xu" % x for x in key_id) + "}")
   print("C public: {" + ", ".join("0x%02xu" % x for x in public) + "}")
   PY
   ```

3. Review the public key and key ID offline. Only after explicit project-owner
approval, add those public values to the kernel-owned trust table with the
init-image purpose, enabled state, and non-revoked state. Keep the trust
table empty until that review is complete. Cross-check the key ID against the
public-key hash before building. Never add the private key to source
control or CI secrets.

4. On the same owner-controlled offline machine, sign the exact `/init` image
using the existing tool (replace the paths and sequence with the intended
release values):

   ```sh
   python3 scripts/create_init_manifest.py \
     --image ./init.elf \
     --private-key ./prosenjitos-init-key/init-ed25519-private.pem \
     --key-id YOUR_32_HEX_CHARACTER_KEY_ID \
     --release-sequence 1 \
     --output ./init.manifest
   ```

   The tool locally verifies the Ed25519 signature before publishing the
manifest. Copy only `init.manifest` and the matching `init.elf` into the
initramfs build input. The manifest must be rebuilt whenever any image byte
changes. Keep the private key offline after signing.

5. Run the negative QEMU matrix and the positive signed-init QEMU test against
the exact public-key-enabled commit and exact release image. A positive
result must prove the expected init identity reaches CPL3; merely seeing a
successful signature or ELF parse is insufficient. Do not mark v1.0
release-ready until this test and the remaining boot/service checks pass.

The current trust-store implementation has no production-key entry and the
kernel does not yet have a durable protected anti-rollback counter. This
procedure documents safe owner-side provisioning; it does not itself enable
execution, establish durable rollback protection, or authorize a release.
