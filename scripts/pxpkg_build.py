#!/usr/bin/env python3
"""Host tool: create Ed25519 keys and build .pxapp packages (needs openssl 3).

  pxpkg_build.py keygen --key release.pem
  pxpkg_build.py build --id com.example.app --name App --publisher Me \
      --version 1.0.0 --binary app.elf --key release.pem --output app.pxapp

Keep the private key out of the repository.
"""
import argparse
import hashlib
import io
import json
import os
import subprocess
import sys
import tarfile
import tempfile
from pathlib import Path
import struct

MAX_PACKAGE_FILE_BYTES = 1024 * 1024


def openssl(*args):
    return subprocess.run(["openssl", *args], check=True, stdout=subprocess.PIPE).stdout


def public_key(key):
    return openssl("pkey", "-in", key, "-pubout", "-outform", "DER")[-32:]


def sign(key, data):
    with tempfile.TemporaryDirectory() as tmp:
        message = Path(tmp, "m")
        message.write_bytes(data)
        return openssl("pkeyutl", "-sign", "-rawin", "-inkey", key, "-in", str(message))


def keygen(a):
    fd = os.open(a.key, os.O_WRONLY | os.O_CREAT | os.O_EXCL, 0o600)
    with os.fdopen(fd, "wb") as out:
        out.write(openssl("genpkey", "-algorithm", "ed25519"))
    pub = public_key(a.key)
    print("public key:", pub.hex())
    print("key id:    ", hashlib.sha256(pub).hexdigest()[:32])


def validate_application_manifest(path, image):
    """Validate the NATIVE_APP v2 sidecar's exact image binding.

    Signature verification remains the kernel's responsibility. The package
    signature covers this sidecar as an ordinary inventoried payload file;
    the loader independently verifies its NATIVE_APP trust domain.
    """
    raw = Path(path).read_bytes()
    if len(raw) != 192 or raw[:8] != b"PROSINIT":
        raise ValueError("application manifest must be exactly 192-byte execution-manifest v2")
    version, header_bytes, total_bytes, algorithm, purpose = struct.unpack_from("<HHIHH", raw, 8)
    if (version, header_bytes, total_bytes, algorithm, purpose) != (2, 192, 192, 1, 2):
        raise ValueError("application manifest must use NATIVE_APP execution-manifest v2")
    image_bytes, abi_major, abi_minor, release_sequence = struct.unpack_from("<QIIQ", raw, 20)
    if image_bytes != len(image) or raw[60:92] != hashlib.sha256(image).digest():
        raise ValueError("application manifest does not bind the exact package executable bytes")
    if abi_major != 1 or abi_minor != 0 or release_sequence == 0:
        raise ValueError("application manifest has unsupported ABI or zero release sequence")
    if not any(raw[44:60]) or not any(raw[92:108]) or raw[124:128] != b"\0" * 4:
        raise ValueError("application manifest has an invalid key/artifact identity or reserved bytes")
    return raw


def build(a):
    binary = Path(a.binary).read_bytes()
    entry = "payload/bin/" + Path(a.binary).name
    payload = {entry: binary}
    if a.application_manifest:
        payload["payload/meta/application.manifest"] = validate_application_manifest(
            a.application_manifest, binary)
    for item in a.file:
        name, source = item.split("=", 1)
        payload_path = "payload/" + name
        if payload_path in payload:
            raise ValueError("duplicate payload path: " + name)
        payload[payload_path] = Path(source).read_bytes()
    for name, data in payload.items():
        if len(data) > MAX_PACKAGE_FILE_BYTES:
            raise ValueError("payload file exceeds 1 MiB package service limit: " + name)
    deps = []
    for item in a.depends:
        package, _, constraint = item.partition(":")
        deps.append({"id": package, "version": constraint or "*"})
    manifest = {
        "abi": "prosenjitos-native-1", "architecture": "x86_64",
        "dependencies": deps, "entry_point": entry,
        "files": [{"path": n, "sha256": hashlib.sha256(d).hexdigest(), "size": len(d)}
                  for n, d in sorted(payload.items())],
        "format": "prosenjitos-pxapp", "format_version": 1, "id": a.id, "name": a.name,
        "permissions": a.permission, "publisher": a.publisher,
        "signature_algorithm": "ed25519",
        "signing_key_id": hashlib.sha256(public_key(a.key)).hexdigest()[:32] if a.key else None,
        "version": a.version,
    }
    raw = (json.dumps(manifest, sort_keys=True, separators=(",", ":"),
                      ensure_ascii=False) + "\n").encode()
    members = [("manifest.json", raw, 0o644),
               ("META/manifest.sha256",
                (hashlib.sha256(raw).hexdigest() + "\n").encode(), 0o644)]
    if a.key:
        members.append(("META/manifest.ed25519", sign(a.key, raw), 0o644))
    members += [(n, d, 0o755 if n == entry else 0o644) for n, d in sorted(payload.items())]
    with tarfile.open(a.output, "w", format=tarfile.USTAR_FORMAT) as archive:
        for name, data, mode in members:
            info = tarfile.TarInfo(name)
            info.size, info.mode, info.mtime = len(data), mode, 0
            archive.addfile(info, io.BytesIO(data))


def main():
    parser = argparse.ArgumentParser(description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = parser.add_subparsers(dest="command", required=True)
    p = sub.add_parser("keygen")
    p.add_argument("--key", required=True)
    p.set_defaults(run=keygen)
    p = sub.add_parser("build")
    for name in ("--id", "--name", "--publisher", "--version", "--binary", "--output"):
        p.add_argument(name, required=True)
    p.add_argument("--key", help="Ed25519 PEM; omit only for unsigned dev packages")
    p.add_argument("--application-manifest",
                   help="192-byte NATIVE_APP v2 sidecar bound to --binary; kernel verifies its signature")
    p.add_argument("--depends", action="append", default=[], metavar="ID[:CONSTRAINT]")
    p.add_argument("--permission", action="append", default=[])
    p.add_argument("--file", action="append", default=[], metavar="PATH=SOURCE")
    p.set_defaults(run=build)
    args = parser.parse_args()
    try:
        args.run(args)
    except (OSError, ValueError, subprocess.CalledProcessError) as error:
        sys.exit(f"pxpkg_build: {error}")


if __name__ == "__main__":
    main()
