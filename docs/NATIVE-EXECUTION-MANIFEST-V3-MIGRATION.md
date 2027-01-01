# Native execution manifest format migration

## Decision

Do not redefine the frozen 160-byte INIT_IMAGE v2 wire format in place.

The execution-manifest work introduced by the native application loader must use a new wire-version number for the expanded 192-byte format. The expanded format carries artifact identity, requested held capabilities, requested syscalls, reserved bytes, and a purpose-separated signature domain. Those fields do not exist in the frozen v2 layout.

## Compatibility contract

- Version 2 remains exactly 160 bytes.
- Version 2 retains the original INIT_IMAGE field offsets and signature offset (96).
- A 160-byte v2 manifest must never be parsed as the expanded format.
- The expanded 192-byte format must use a distinct version number (v3) and its own parser/encoder/test vectors.
- The v3 parser must reject v2-sized input, v3 trailing bytes, unknown purposes, unknown authority bits, nonzero reserved bytes, zero artifact identity, and unsupported ABI values.
- Signature verification must use a purpose-specific domain tag and sign only the canonical prefix defined by v3.
- INIT_IMAGE and NATIVE_APP authorization must share the same trust-store policy and one-shot authorization mechanism; callers must state the expected purpose at consume time.
- No compatibility fallback may reinterpret a failed v3 parse as v2 or vice versa.

## Integration constraints

The integration must preserve the existing staged process lifecycle: child remains undiscoverable until admission, authorization is bound to the exact retained process object, the token is single-use, and every rollback path clears authorization and releases the retained reference and immutable image snapshot.

The trust store must fail closed when no production publisher/artifact policy is provisioned. Tests may use test-only keys and fixtures; production must not silently accept test identities.

## Required verification

1. Keep the original v2 parser and its host tests byte-for-byte compatible with the frozen 160-byte contract.
2. Add v3 parser/encoder golden vectors for all supported purposes.
3. Add negative tests for version/length confusion and all reserved/unknown authority fields.
4. Verify purpose separation (a signature for one purpose must fail for another).
5. Verify artifact identity, key-purpose binding, release floor, capability/syscall ceilings, and rollback rejection.
6. Exercise one-shot authorization against the staged child process, including wrong-process, wrong-purpose, replay, mutation-after-authorization, and rollback cleanup cases.
7. Run all required QEMU BIOS/UEFI, 2/4/8-vCPU, and repeated SMP acceptance tests without skips.

This migration note is a compatibility decision, not a claim that the implementation or tests are complete.
