#!/usr/bin/env bash
# Host tests for the native package manager. Does not boot the OS.
set -euo pipefail
cd "$(dirname "$0")/.."
out=build/pkg-test
rm -rf "$out"
mkdir -p "$out/fixtures"
f="$out/fixtures"
build="python3 scripts/pxpkg_build.py build --name App --publisher Test"

bash scripts/test_pkg_stream.sh
python3 tests/test_pxpkg_execution_manifest.py

python3 scripts/pxpkg_build.py keygen --key "$f/a.pem" >/dev/null
python3 scripts/pxpkg_build.py keygen --key "$f/b.pem" >/dev/null
for k in a b; do
    openssl pkey -in "$f/$k.pem" -pubout -outform DER | tail -c 32 > "$f/$k.pub"
done

# Minimal ELF64 x86-64 ET_EXEC header fixtures.
python3 - "$f" <<'PY'
import struct, sys
for n in (1, 2, 3):
    h = bytearray(64)
    h[:7] = b"\x7fELF\x02\x01\x01"
    struct.pack_into("<HH", h, 16, 2, 62)
    open(f"{sys.argv[1]}/app{n}", "wb").write(bytes(h) + bytes([n]) * 700)
PY
printf 'data\n' > "$f/data"

app="--id com.test.app"
$build $app --version 1.0.0 --binary "$f/app1" --key "$f/a.pem" --file share/d/x="$f/data" --output "$f/v1.pxapp"
$build $app --version 2.0.0 --binary "$f/app2" --key "$f/a.pem" --output "$f/v2.pxapp"
$build $app --version 3.0.0 --binary "$f/app3" --key "$f/a.pem" --file share/d/e/y="$f/data" --output "$f/v3.pxapp"
$build $app --version 4.0.0 --binary "$f/app1" --key "$f/a.pem" --permission net.client --output "$f/perm.pxapp"
$build $app --version 5.0.0 --binary "$f/app1" --key "$f/b.pem" --output "$f/otherkey.pxapp"
$build $app --version 9.0.0 --binary "$f/app1" --output "$f/unsigned.pxapp"
# Build an independently signed NATIVE_APP v2 sidecar for atomic package/loader handoff tests.
openssl genpkey -algorithm ed25519 -out "$f/native-app.pem"
python3 - "$f/app1" "$f/native-app.pem" "$f/native.manifest" <<'PY'
import hashlib, pathlib, struct, subprocess, sys, tempfile
image_path, key_path, output_path = sys.argv[1:]
image = pathlib.Path(image_path).read_bytes()
der = subprocess.check_output(["openssl", "pkey", "-in", key_path, "-pubout", "-outform", "DER"])
prefix = bytearray(128)
prefix[:8] = b"PROSINIT"
struct.pack_into("<HHIHH", prefix, 8, 2, 192, 192, 1, 2)
struct.pack_into("<QIIQ", prefix, 20, len(image), 1, 0, 1)
prefix[44:60] = hashlib.sha256(der[-32:]).digest()[:16]
prefix[60:92] = hashlib.sha256(image).digest()
prefix[92:108] = bytes.fromhex("50524f53454e4a49544f534e41505001")
with tempfile.TemporaryDirectory() as d:
    msg, sig = pathlib.Path(d)/"message", pathlib.Path(d)/"signature"
    msg.write_bytes(b"ProsenjitOS:execution-manifest:v2:NATIVE_APP\0" + prefix)
    subprocess.run(["openssl", "pkeyutl", "-sign", "-rawin", "-inkey", key_path,
                    "-in", str(msg), "-out", str(sig)], check=True)
    signature = sig.read_bytes()
assert len(signature) == 64
pathlib.Path(output_path).write_bytes(prefix + signature)
PY
$build --id com.test.nativeapp --version 1.0.0 --binary "$f/app1" --key "$f/a.pem" --application-manifest "$f/native.manifest" --output "$f/native.pxapp"

# 100 MiB payload fixture proves that builder and installed-file verification
# are streaming rather than constrained by the former 1 MiB scratch limit.
python3 - "$f/large.bin" <<'PY'
import sys
chunk = bytes((i * 37 + 11) & 255 for i in range(1024 * 1024))
with open(sys.argv[1], "wb") as out:
    for _ in range(100):
        out.write(chunk)
PY
$build --id com.test.large --version 1.0.0 --binary "$f/app1" --key "$f/a.pem" --file share/large.bin="$f/large.bin" --output "$f/large.pxapp"

$build --id com.test.lib --version 1.2.0 --binary "$f/app1" --key "$f/a.pem" --output "$f/lib.pxapp"
$build $app --version 1.0.0 --binary "$f/app2" --key "$f/a.pem" --depends com.test.lib:^1.0.0 --output "$f/dep.pxapp"

src="user/pkg/pkg_format.c user/pkg/pkg_store.c kernel/security_file.c kernel/security_signature.c
     kernel/sha512.c kernel/ed25519_field.c kernel/ed25519_point.c kernel/ed25519_scalar.c"
inc="-Iuser/pkg -Ikernel/include -Iinclude"
CC="${CC:-gcc}"

# Strict warnings on the new code, in the same mode the kernel uses.
for s in user/pkg/*.c; do
    $CC -std=c11 -ffreestanding -fno-pie -mno-red-zone -mno-sse -mno-mmx -O2 \
        -Wall -Wextra -Werror -pedantic $inc -c "$s" -o "$out/$(basename "$s" .c).o"
done

$CC -std=gnu11 -g -O1 -Wall -Wextra -Werror -fsanitize=address,undefined \
    -fno-sanitize-recover=all $inc $src tests/pkg_test.c -o "$out/pkg_test"
"$out/pkg_test" "$f"

# Command-line smoke test on a real filesystem.
$CC -std=c11 -O2 -Wall -Wextra -Werror $inc $src tools/pxpkg.c -o "$out/pxpkg"
mkdir "$out/root"
key="$(od -An -tx1 "$f/a.pub" | tr -d ' \n'):com.test."
px() { "$out/pxpkg" --root "$out/root" --key "$key" "$@"; }
px install "$f/v1.pxapp"
px install "$f/v2.pxapp"
px verify com.test.app
px rollback com.test.app
test "$(px list)" = "com.test.app 1.0.0"
px remove com.test.app
test -z "$(find "$out/root/store" -mindepth 1)"
echo "CLI smoke ok"
bash scripts/test_pkg_gate_concurrency.sh
