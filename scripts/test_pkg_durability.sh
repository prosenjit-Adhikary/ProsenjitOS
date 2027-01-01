#!/usr/bin/env bash
# Package store on the real ProsenjitFS with a volatile write cache (host only).
set -euo pipefail
cd "$(dirname "$0")/.."
out=build/pkg-durability
rm -rf "$out"; mkdir -p "$out/obj"
py="python3 scripts/pxpkg_build.py"
$py keygen --key "$out/k.pem" >/dev/null
openssl pkey -in "$out/k.pem" -pubout -outform DER | tail -c 32 > "$out/pub"
python3 - "$out/app" <<'PY'
import struct, sys
h = bytearray(64); h[:7] = b"\x7fELF\x02\x01\x01"; struct.pack_into("<HH", h, 16, 2, 62)
open(sys.argv[1], "wb").write(bytes(h) + b"A" * 900)
PY
for spec in "v1 com.test.app 1.0.0" "v2 com.test.app 2.0.0" "lib com.test.lib 1.0.0"; do
    set -- $spec
    $py build --id "$2" --version "$3" --name N --publisher P --binary "$out/app" \
        --key "$out/k.pem" --output "$out/$1"
done
inc="-Iuser/pkg -Ikernel/include -Iinclude"
flags="-std=gnu11 -O2 -g -fno-builtin"
objs=()
for s in kernel/vfs.c kernel/block.c user/pkg/pkg_format.c user/pkg/pkg_store.c \
         kernel/security_file.c kernel/security_signature.c kernel/sha512.c \
         kernel/ed25519_field.c kernel/ed25519_point.c kernel/ed25519_scalar.c \
         tests/pkg_durability_stubs.c; do
    o="$out/obj/$(basename "$s" .c).o"
    ${CC:-gcc} $flags $inc -c "$s" -o "$o"
    objs+=("$o")
done
${CC:-gcc} $flags $inc -w -ffunction-sections tests/pkg_durability_test.c "${objs[@]}" \
    -Wl,--gc-sections -o "$out/test"
# Multi-extent truncate regression is owned by PR #1047; this target tests package durability only.
echo "== real ProsenjitFS flush"; "$out/test" "$out"
echo "== negative: flush lies";    ! "$out/test" "$out" noop
echo "== negative: flush fails";   "$out/test" "$out" fail
echo "== adapter sync disabled: install (ProsenjitFS internal ordering only)"
PKG_NOSYNC=1 PKG_OP=0 "$out/test" "$out"
echo "== adapter sync disabled: rollback (ProsenjitFS internal ordering only)"
PKG_NOSYNC=1 PKG_OP=2 "$out/test" "$out"