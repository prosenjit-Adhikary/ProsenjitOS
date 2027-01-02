#!/usr/bin/env bash
set -euo pipefail

INSTALLER="${1:?installer executable required}"
SOURCE_DISK="${2:?formatted source disk required}"
WORK="${3:?work directory required}"
TEST_DIR="$WORK/init-installer-negative-tests"
mkdir -p "$TEST_DIR"

command -v python3 >/dev/null 2>&1
command -v sha256sum >/dev/null 2>&1
[[ -x "$INSTALLER" ]] || { echo "missing installer executable: $INSTALLER" >&2; exit 1; }
[[ -f "$SOURCE_DISK" ]] || { echo "missing formatted source disk: $SOURCE_DISK" >&2; exit 1; }

python3 - "$TEST_DIR/init.elf" "$TEST_DIR/init.manifest" <<'PY'
import hashlib
import struct
import sys

image_path, manifest_path = sys.argv[1:]
image = b"not-a-runnable-init-image"
manifest = bytearray(160)
manifest[0:8] = b"PROSINIT"
struct.pack_into("<HHIHH", manifest, 8, 1, 160, 160, 1, 0)
struct.pack_into("<QIIQ", manifest, 20, len(image), 1, 0, 1)
manifest[44:60] = bytes.fromhex(
    "e2dbb2714f052e6742b8f00f026056e5"
)
manifest[60:92] = hashlib.sha256(image).digest()
# A matching digest with an all-zero signature must still fail Ed25519.
manifest[96:160] = bytes(64)
with open(image_path, "wb") as stream:
    stream.write(image)
with open(manifest_path, "wb") as stream:
    stream.write(manifest)
PY

cp "$SOURCE_DISK" "$TEST_DIR/should-remain-unchanged.img"
before="$(sha256sum "$TEST_DIR/should-remain-unchanged.img" | awk '{print $1}')"

if "$INSTALLER" "$TEST_DIR/should-remain-unchanged.img" \
     "$TEST_DIR/init.elf" "$TEST_DIR/init.manifest" \
     >"$TEST_DIR/rejected.stdout" 2>"$TEST_DIR/rejected.stderr"; then
  echo "Installer accepted a manifest with an invalid Ed25519 signature" >&2
  exit 1
fi
grep -Fq "Ed25519 signature is invalid" "$TEST_DIR/rejected.stderr" || {
  cat "$TEST_DIR/rejected.stderr" >&2
  echo "Installer did not report the expected fail-closed signature rejection" >&2
  exit 1
}
after="$(sha256sum "$TEST_DIR/should-remain-unchanged.img" | awk '{print $1}')"
[[ "$before" == "$after" ]] || {
  echo "Installer modified the disk image before signature acceptance" >&2
  exit 1
}

# Nonzero reserved-field and image/manifest digest mismatch are rejected
# before a disk image is opened or any filesystem mutation starts.
python3 - "$TEST_DIR/init.manifest" "$TEST_DIR/reserved-field.manifest" \
  "$TEST_DIR/tampered-digest.manifest" <<'PY'
import pathlib
import sys

source = bytearray(pathlib.Path(sys.argv[1]).read_bytes())
reserved_field = bytearray(source)
reserved_field[18:20] = (2).to_bytes(2, "little")
pathlib.Path(sys.argv[2]).write_bytes(reserved_field)
tampered = bytearray(source)
tampered[60] ^= 1
pathlib.Path(sys.argv[3]).write_bytes(tampered)
PY
for manifest in "$TEST_DIR/reserved-field.manifest" \
                "$TEST_DIR/tampered-digest.manifest"; do
  if "$INSTALLER" "$TEST_DIR/does-not-exist.img" \
       "$TEST_DIR/init.elf" "$manifest" >/dev/null 2>&1; then
    echo "Installer accepted reserved-field/digest-invalid manifest: $manifest" >&2
    exit 1
  fi
done

echo "Signed INIT_IMAGE installer fail-closed host tests passed."
