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
import re
import subprocess
import sys
import tarfile
import tempfile
from pathlib import Path


MAX_IMAGE_SIZE = 128 * 1024 * 1024
ID_RE = re.compile(r"^[a-z][a-z0-9-]*(\.[a-z][a-z0-9-]*)+$")
VERSION_RE = re.compile(r"^(0|[1-9][0-9]*)\.(0|[1-9][0-9]*)\.(0|[1-9][0-9]*)$")
PERMISSION_RE = re.compile(r"^[a-z][a-z0-9.-]*$")
DEPENDENCY_RE = re.compile(r"^(?:\*|(?:\^|>=|=)?(?:0|[1-9][0-9]*)\.(?:0|[1-9][0-9]*)\.(?:0|[1-9][0-9]*))$")

def bounded_text(value, label, max_bytes=128):
    try:
        encoded = value.encode("utf-8")
    except UnicodeEncodeError as error:
        raise ValueError(f"{label} is not valid UTF-8") from error
    if not encoded or len(encoded) > max_bytes or any(byte < 0x20 for byte in encoded):
        raise ValueError(f"{label} must be 1..{max_bytes} UTF-8 bytes without control characters")


def validate_payload_path(path):
    encoded = path.encode("utf-8")
    if len(encoded) > 240 or not path.startswith("payload/"):
        raise ValueError(f"invalid package path: {path!r}")
    for component in path[8:].split("/"):
        if not component or len(component.encode("utf-8")) > 128 or component in (".", ".."):
            raise ValueError(f"invalid package path: {path!r}")
        if component[0] == "." or any(not (c.isascii() and (c.isalnum() or c in "_.-"))
                                       for c in component):
            raise ValueError(f"invalid package path: {path!r}")

def validate_no_path_conflicts(paths):
    ordered = sorted(paths)
    for index, path in enumerate(ordered):
        for other in ordered[index + 1:]:
            if other == path or other.startswith(path + "/"):
                raise ValueError(f"conflicting payload paths: {path!r} and {other!r}")

def validate_version(version, label="version"):
    match = VERSION_RE.fullmatch(version)
    if not match or any(int(part) > 0xffffffff for part in match.groups()):
        raise ValueError(f"invalid {label}: {version!r}")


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


def build(a):
    if not ID_RE.fullmatch(a.id):
        raise ValueError(f"invalid package id: {a.id!r}")
    validate_version(a.version)
    bounded_text(a.name, "name")
    bounded_text(a.publisher, "publisher")

    binary_path = Path(a.binary)
    binary = binary_path.read_bytes()
    entry = "payload/bin/" + binary_path.name
    validate_payload_path(entry)
    if len(binary) > MAX_IMAGE_SIZE:
        raise ValueError("executable exceeds the package size limit")
    payload = {entry: binary}

    for item in a.file:
        name, separator, source = item.partition("=")
        if not separator or not source:
            raise ValueError(f"invalid --file value: {item!r}; expected PATH=SOURCE")
        package_path = "payload/" + name
        validate_payload_path(package_path)
        if package_path in payload:
            raise ValueError(f"duplicate package path: {package_path}")
        payload[package_path] = Path(source).read_bytes()

    validate_no_path_conflicts(payload)
    if sum(map(len, payload.values())) > MAX_IMAGE_SIZE:
        raise ValueError("uncompressed package payload exceeds the size limit")

    deps = []
    seen_deps = set()
    for item in a.depends:
        package, separator, constraint = item.partition(":")
        constraint = constraint if separator else "*"
        if not ID_RE.fullmatch(package) or not DEPENDENCY_RE.fullmatch(constraint):
            raise ValueError(f"invalid dependency: {item!r}")
        if package in seen_deps or package == a.id:
            raise ValueError(f"duplicate or self dependency: {package}")
        seen_deps.add(package)
        deps.append({"id": package, "version": constraint})

    permissions = []
    for permission in a.permission:
        if not PERMISSION_RE.fullmatch(permission) or permission in permissions:
            raise ValueError(f"invalid or duplicate permission: {permission!r}")
        bounded_text(permission, "permission", 64)
        permissions.append(permission)

    key_id = hashlib.sha256(public_key(a.key)).hexdigest()[:32] if a.key else None
    manifest = {
        "abi": "prosenjitos-native-1", "architecture": "x86_64",
        "dependencies": deps, "entry_point": entry,
        "files": [{"path": name, "sha256": hashlib.sha256(data).hexdigest(), "size": len(data)}
                  for name, data in sorted(payload.items())],
        "format": "prosenjitos-pxapp", "format_version": 1, "id": a.id, "name": a.name,
        "permissions": permissions, "publisher": a.publisher,
        "signature_algorithm": "ed25519",
        "signing_key_id": key_id,
        "version": a.version,
    }
    raw = (json.dumps(manifest, sort_keys=True, separators=(",", ":"),
                      ensure_ascii=False) + "\n").encode("utf-8")
    members = [("manifest.json", raw, 0o644),
               ("META/manifest.sha256",
                (hashlib.sha256(raw).hexdigest() + "\n").encode(), 0o644)]
    if a.key:
        members.append(("META/manifest.ed25519", sign(a.key, raw), 0o644))
    members += [(name, data, 0o755 if name == entry else 0o644)
                for name, data in sorted(payload.items())]
    with tarfile.open(a.output, "w", format=tarfile.USTAR_FORMAT) as archive:
        for name, data, mode in members:
            info = tarfile.TarInfo(name)
            info.size, info.mode, info.mtime = len(data), mode, 0
            archive.addfile(info, io.BytesIO(data))
    if Path(a.output).stat().st_size > MAX_IMAGE_SIZE:
        Path(a.output).unlink(missing_ok=True)
        raise ValueError("package archive exceeds the 128 MiB limit")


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
    p.add_argument("--depends", action="append", default=[], metavar="ID[:CONSTRAINT]")
    p.add_argument("--permission", action="append", default=[])
    p.add_argument("--file", action="append", default=[], metavar="PATH=SOURCE")
    p.set_defaults(run=build)
    args = parser.parse_args()
    try:
        args.run(args)
    except (OSError, ValueError, UnicodeError, subprocess.CalledProcessError) as error:
        sys.exit(f"pxpkg_build: {error}")


if __name__ == "__main__":
    main()
