#!/usr/bin/env bash
set -euo pipefail

INSTALLER_SOURCE="$1"
SOURCE_DISK="$2"
BUILD_DIR="$3"
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
[[ -f "$INSTALLER_SOURCE" ]] || { echo "missing installer source" >&2; exit 1; }
[[ -f "$SOURCE_DISK" ]] || { echo "missing formatted source disk" >&2; exit 1; }
command -v openssl >/dev/null 2>&1
command -v python3 >/dev/null 2>&1

WORK="$(mktemp -d "$BUILD_DIR/init-installer-positive.XXXXXX")"
cleanup() {
  rm -rf -- "$WORK"
}
trap cleanup EXIT INT TERM

openssl genpkey -algorithm ED25519 -out "$WORK/test-only-private.pem"
openssl pkey -in "$WORK/test-only-private.pem" -pubout -outform DER \
  -out "$WORK/test-only-public.der"

KEY_ID="$(python3 - "$WORK/test-only-public.der" "$WORK/test-trust-store.c" <<'PY'
import hashlib
import pathlib
import sys

der = pathlib.Path(sys.argv[1]).read_bytes()
spki = bytes.fromhex("302a300506032b6570032100")
if len(der) != len(spki) + 32 or not der.startswith(spki):
    raise SystemExit("generated test key is not an Ed25519 SubjectPublicKeyInfo")
public_key = der[len(spki):]
key_id = hashlib.sha256(public_key).digest()[:16]

def c_array(data):
    return ", ".join(f"0x{value:02x}u" for value in data)

source = f"""
#include <stdint.h>
#include "init_trust_store.h"

static const uint8_t test_key_id[PROS_INIT_MANIFEST_KEY_ID_BYTES] = {{
    {c_array(key_id)}
}};
static const uint8_t test_public_key[32] = {{
    {c_array(public_key)}
}};

static int test_bytes_equal(const uint8_t *a, const uint8_t *b,
                            uint32_t length)
{{
    uint8_t difference = 0u;
    if (!a || !b)
        return 0;
    for (uint32_t i = 0u; i < length; ++i)
        difference |= (uint8_t)(a[i] ^ b[i]);
    return difference == 0u;
}}

int pros_init_trust_key_lookup(
    const uint8_t key_id[PROS_INIT_MANIFEST_KEY_ID_BYTES],
    enum pros_init_key_purpose purpose, const uint8_t **public_key)
{{
    if (public_key)
        *public_key = 0;
    if (!key_id || !public_key)
        return PROS_INIT_TRUST_KEY_EINVAL;
    if (purpose != PROS_INIT_KEY_PURPOSE_INIT_IMAGE ||
        !test_bytes_equal(key_id, test_key_id, sizeof(test_key_id)))
        return PROS_INIT_TRUST_KEY_UNKNOWN;
    *public_key = test_public_key;
    return PROS_INIT_TRUST_KEY_OK;
}}

"""
pathlib.Path(sys.argv[2]).write_text(source, encoding="utf-8")
print(key_id.hex())
PY
)"

printf 'signed installer positive integration payload\n' > "$WORK/test-init.elf"
python3 "$ROOT/scripts/create_init_manifest.py" \
  --image "$WORK/test-init.elf" \
  --private-key "$WORK/test-only-private.pem" \
  --key-id "$KEY_ID" \
  --release-sequence 1 \
  --output "$WORK/test-init.manifest"

gcc -std=c11 -D_POSIX_C_SOURCE=200809L -O2 -Wall -Wextra -Werror \
  -ffunction-sections -fdata-sections -fno-builtin \
  -I"$ROOT/kernel/include" -I"$ROOT/include" \
  "$INSTALLER_SOURCE" \
  "$ROOT/kernel/vfs.c" "$ROOT/kernel/prosenjitfs.c" \
  "$ROOT/kernel/init_manifest.c" "$WORK/test-trust-store.c" \
  "$ROOT/kernel/security_file.c" "$ROOT/kernel/security_signature.c" \
  "$ROOT/kernel/sha512.c" "$ROOT/kernel/ed25519_field.c" \
  "$ROOT/kernel/ed25519_point.c" "$ROOT/kernel/ed25519_scalar.c" \
  -Wl,--gc-sections -Wl,-u,process_current \
  -o "$WORK/test-install-prosenjit-init"

cp -- "$SOURCE_DISK" "$WORK/positive-init.img"
"$WORK/test-install-prosenjit-init" "$WORK/positive-init.img" \
  "$WORK/test-init.elf" "$WORK/test-init.manifest" > "$WORK/install.log"
grep -Fq "Owner-signed /init and /init.manifest installed and byte-verified." \
  "$WORK/install.log"
grep -Fq "ProsenjitFS /init executable mode: 0755 verified." \
  "$WORK/install.log"

# A second identical install must be idempotent and pass all read-back checks.
"$WORK/test-install-prosenjit-init" "$WORK/positive-init.img" \
  "$WORK/test-init.elf" "$WORK/test-init.manifest" > "$WORK/idempotent.log"
grep -Fq "Owner-signed /init and /init.manifest installed and byte-verified." \
  "$WORK/idempotent.log"
grep -Fq "ProsenjitFS /init executable mode: 0755 verified." \
  "$WORK/idempotent.log"

# A signed image larger than the fixed PFS partition must be rejected
# during the read-only capacity preflight, before the disk image is changed.
dd if=/dev/zero of="$WORK/oversized-init.elf" bs=1M count=1 status=none
python3 "$ROOT/scripts/create_init_manifest.py" \
  --image "$WORK/oversized-init.elf" \
  --private-key "$WORK/test-only-private.pem" \
  --key-id "$KEY_ID" \
  --release-sequence 2 \
  --output "$WORK/oversized-init.manifest"

cp -- "$SOURCE_DISK" "$WORK/oversized-init.img"
oversized_before="$(sha256sum "$WORK/oversized-init.img" | awk '{print $1}')"
if "$WORK/test-install-prosenjit-init" "$WORK/oversized-init.img" \
     "$WORK/oversized-init.elf" "$WORK/oversized-init.manifest" \
     >"$WORK/oversized.stdout" 2>"$WORK/oversized.stderr"; then
  echo "Installer accepted an INIT_IMAGE that cannot fit the native PFS partition" >&2
  exit 1
fi
grep -Fq "insufficient free ProsenjitFS blocks" "$WORK/oversized.stderr" || {
  cat "$WORK/oversized.stderr" >&2
  echo "Oversized INIT_IMAGE was not rejected by the expected capacity preflight" >&2
  exit 1
}
oversized_after="$(sha256sum "$WORK/oversized-init.img" | awk '{print $1}')"
[[ "$oversized_before" == "$oversized_after" ]] || {
  echo "Capacity rejection modified the native disk image" >&2
  exit 1
}

echo "Signed INIT_IMAGE install capacity preflight test passed."
echo "Signed INIT_IMAGE install positive host integration test passed."
