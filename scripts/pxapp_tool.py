#!/usr/bin/env python3
"""Create and inspect unsigned development .pxapp fixtures.

This host tool is not the ProsenjitOS security boundary or installer. Trusted
release packages still require the native package manager and Ed25519 signer.
"""
from __future__ import annotations

import argparse
import hashlib
import io
import json
import re
import struct
import sys
import tarfile
from pathlib import Path, PurePosixPath

MAX_ENTRIES = 4096
MAX_TOTAL_SIZE = 512 * 1024 * 1024
MAX_MEMBER_SIZE = 128 * 1024 * 1024
MAX_MANIFEST_SIZE = 64 * 1024
FORMAT = "prosenjitos-pxapp"
FORMAT_VERSION = 1
ABI = "prosenjitos-native-1"
ARCH = "x86_64"
PACKAGE_ID_RE = re.compile(r"^[a-z][a-z0-9-]*(?:\.[a-z][a-z0-9-]*)+$")
SEMVER_RE = re.compile(r"^(0|[1-9][0-9]*)\.(0|[1-9][0-9]*)\.(0|[1-9][0-9]*)$")


class PackageError(ValueError):
    pass


def _json_no_duplicates(pairs):
    result = {}
    for key, value in pairs:
        if key in result:
            raise PackageError(f"duplicate JSON key: {key}")
        result[key] = value
    return result


def _safe_path(value: str) -> str:
    if not isinstance(value, str) or not value or len(value) > 240:
        raise PackageError("invalid package path length")
    if "\\" in value or value.startswith("/") or "\x00" in value:
        raise PackageError(f"unsafe package path: {value!r}")
    path = PurePosixPath(value)
    if path.is_absolute() or any(part in ("", ".", "..") for part in value.split("/")):
        raise PackageError(f"unsafe package path: {value!r}")
    if str(path) != value:
        raise PackageError(f"non-normalized package path: {value!r}")
    if not re.fullmatch(r"[A-Za-z0-9._/-]+", value):
        raise PackageError(f"unsupported package path character: {value!r}")
    return value


def _read_elf64_x86_64(path: Path) -> None:
    with path.open("rb") as stream:
        header = stream.read(64)
    if len(header) != 64 or header[:4] != b"\x7fELF":
        raise PackageError("entry point is not a complete ELF64 executable")
    if header[4] != 2 or header[5] != 1 or header[6] != 1:
        raise PackageError("entry point must be ELF64, little-endian, version 1")
    elf_type, machine = struct.unpack_from("<HH", header, 16)
    if elf_type != 2 or machine != 62:
        raise PackageError("entry point must be x86-64 ET_EXEC (no dynamic PIE yet)")


def _validate_manifest(manifest: dict) -> None:
    required = {
        "format", "format_version", "id", "name", "publisher", "version", "architecture",
        "abi", "entry_point", "dependencies", "permissions", "files",
        "signature_algorithm", "signing_key_id",
    }
    if not isinstance(manifest, dict) or set(manifest) != required:
        raise PackageError("manifest fields do not match the strict v1 schema")
    if manifest["format"] != FORMAT or type(manifest["format_version"]) is not int or manifest["format_version"] != 1:
        raise PackageError("unsupported package format/version")
    if not isinstance(manifest["id"], str) or not PACKAGE_ID_RE.fullmatch(manifest["id"]):
        raise PackageError("invalid reverse-DNS package id")
    if not isinstance(manifest["name"], str) or not manifest["name"].strip() or len(manifest["name"]) > 128 or any(ord(ch) < 32 for ch in manifest["name"]):
        raise PackageError("invalid application name")
    if not isinstance(manifest["publisher"], str) or not manifest["publisher"].strip() or len(manifest["publisher"]) > 128 or any(ord(ch) < 32 for ch in manifest["publisher"]):
        raise PackageError("invalid publisher name")
    if manifest["signature_algorithm"] != "ed25519":
        raise PackageError("unsupported package signature algorithm")
    key_id = manifest["signing_key_id"]
    if key_id is not None and (not isinstance(key_id, str) or not re.fullmatch(r"[0-9a-f]{32}", key_id)):
        raise PackageError("signing_key_id must be a 32-character lowercase key fingerprint or null for development")
    if not isinstance(manifest["version"], str) or not SEMVER_RE.fullmatch(manifest["version"]):
        raise PackageError("version must be MAJOR.MINOR.PATCH")
    if manifest["architecture"] != ARCH or manifest["abi"] != ABI:
        raise PackageError("unsupported architecture or native ABI")
    entry = _safe_path(manifest["entry_point"])
    if not entry.startswith("payload/bin/"):
        raise PackageError("entry_point must be inside payload/bin/")
    if not isinstance(manifest["dependencies"], list) or len(manifest["dependencies"]) > 128:
        raise PackageError("invalid dependencies list")
    dependency_ids = set()
    for dep in manifest["dependencies"]:
        if not isinstance(dep, dict) or set(dep) != {"id", "version"}:
            raise PackageError("dependency entries require id and version")
        if not isinstance(dep["id"], str) or not PACKAGE_ID_RE.fullmatch(dep["id"]):
            raise PackageError("invalid dependency package id")
        if dep["id"] == manifest["id"] or dep["id"] in dependency_ids:
            raise PackageError("self or duplicate package dependency")
        dependency_ids.add(dep["id"])
        if not isinstance(dep["version"], str) or not dep["version"] or len(dep["version"]) > 64:
            raise PackageError("invalid dependency version constraint")
    if not isinstance(manifest["permissions"], list) or len(manifest["permissions"]) > 64:
        raise PackageError("invalid permissions list")
    if any(not isinstance(p, str) or not re.fullmatch(r"[a-z][a-z0-9.-]{0,63}", p) for p in manifest["permissions"]) or len(set(manifest["permissions"])) != len(manifest["permissions"]):
        raise PackageError("invalid or duplicate permission identifier")
    if not isinstance(manifest["files"], list) or not manifest["files"] or len(manifest["files"]) > MAX_ENTRIES:
        raise PackageError("invalid file inventory")
    seen = set()
    for item in manifest["files"]:
        if not isinstance(item, dict) or set(item) != {"path", "size", "sha256"}:
            raise PackageError("file inventory entries require path, size, sha256")
        path = _safe_path(item["path"])
        if not path.startswith("payload/") or path in seen:
            raise PackageError("duplicate or non-payload inventory path")
        seen.add(path)
        if type(item["size"]) is not int or item["size"] < 0 or item["size"] > MAX_MEMBER_SIZE:
            raise PackageError("invalid inventory size")
        if not isinstance(item["sha256"], str) or not re.fullmatch(r"[0-9a-f]{64}", item["sha256"]):
            raise PackageError("invalid SHA-256 digest")
    if entry not in seen:
        raise PackageError("entry point is not listed in the payload inventory")


def _canonical_json(value: dict) -> bytes:
    return (json.dumps(value, sort_keys=True, separators=(",", ":"), ensure_ascii=False) + "\n").encode("utf-8")


def _tar_add_bytes(archive: tarfile.TarFile, name: str, data: bytes, mode: int = 0o644) -> None:
    info = tarfile.TarInfo(name)
    info.size = len(data)
    info.mode = mode
    info.uid = 0
    info.gid = 0
    info.uname = ""
    info.gname = ""
    info.mtime = 0
    archive.addfile(info, io.BytesIO(data))


def create_package(args) -> None:
    binary = Path(args.binary)
    if not binary.is_file():
        raise PackageError("binary file does not exist")
    _read_elf64_x86_64(binary)
    if binary.stat().st_size > MAX_MEMBER_SIZE:
        raise PackageError("binary exceeds per-file size limit")
    executable_name = binary.name
    if not re.fullmatch(r"[A-Za-z0-9._-]{1,96}", executable_name):
        raise PackageError("binary filename contains unsupported characters")
    payload = {f"payload/bin/{executable_name}": binary.read_bytes()}
    if args.desktop_entry:
        data = Path(args.desktop_entry).read_bytes()
        if len(data) > 64 * 1024:
            raise PackageError("desktop entry too large")
        payload["payload/share/applications/" + args.id + ".desktop"] = data
    if args.icon:
        icon = Path(args.icon)
        if icon.suffix.lower() not in (".png", ".svg"):
            raise PackageError("icon must be PNG or SVG")
        payload["payload/share/icons/" + args.id + icon.suffix.lower()] = icon.read_bytes()
    if len(payload) + 2 > MAX_ENTRIES or sum(map(len, payload.values())) > MAX_TOTAL_SIZE:
        raise PackageError("package exceeds resource limits")
    files = [
        {"path": name, "size": len(data), "sha256": hashlib.sha256(data).hexdigest()}
        for name, data in sorted(payload.items())
    ]
    manifest = {
        "format": FORMAT, "format_version": FORMAT_VERSION, "id": args.id,
        "name": args.name, "publisher": args.publisher, "version": args.version, "architecture": ARCH,
        "abi": ABI, "entry_point": f"payload/bin/{executable_name}",
        "dependencies": [], "permissions": [], "files": files,
        "signature_algorithm": "ed25519", "signing_key_id": None,
    }
    _validate_manifest(manifest)
    manifest_bytes = _canonical_json(manifest)
    if len(manifest_bytes) > MAX_MANIFEST_SIZE:
        raise PackageError("manifest exceeds size limit")
    output = Path(args.output)
    if output.suffix != ".pxapp":
        raise PackageError("output filename must end in .pxapp")
    output.parent.mkdir(parents=True, exist_ok=True)
    with tarfile.open(output, "w", format=tarfile.USTAR_FORMAT) as archive:
        _tar_add_bytes(archive, "manifest.json", manifest_bytes)
        _tar_add_bytes(archive, "META/manifest.sha256", (hashlib.sha256(manifest_bytes).hexdigest() + "\n").encode("ascii"))
        for name, data in sorted(payload.items()):
            _tar_add_bytes(archive, name, data, 0o755 if name == manifest["entry_point"] else 0o644)
    print(f"created unsigned development package: {output}")


def inspect_package(args) -> None:
    package = Path(args.package)
    if not package.is_file() or package.stat().st_size > MAX_TOTAL_SIZE + 16 * 1024 * 1024:
        raise PackageError("package missing or exceeds archive size limit")
    members = {}
    member_modes = {}
    total = 0
    with tarfile.open(package, "r:") as archive:
        for member in archive:
            if len(members) >= MAX_ENTRIES:
                raise PackageError("too many archive members")
            name = _safe_path(member.name)
            if name in members:
                raise PackageError(f"duplicate archive path: {name}")
            if not member.isfile():
                raise PackageError(f"unsupported archive member type: {name}")
            if member.mode & 0o7022:
                raise PackageError(f"unsafe archive mode bits: {name}")
            if member.size < 0 or member.size > MAX_MEMBER_SIZE:
                raise PackageError(f"archive member too large: {name}")
            total += member.size
            if total > MAX_TOTAL_SIZE:
                raise PackageError("expanded package exceeds size limit")
            stream = archive.extractfile(member)
            if stream is None:
                raise PackageError(f"cannot read archive member: {name}")
            data = stream.read(member.size + 1)
            if len(data) != member.size:
                raise PackageError(f"truncated or oversized archive member: {name}")
            members[name] = data
            member_modes[name] = member.mode
    if "manifest.json" not in members or "META/manifest.sha256" not in members:
        raise PackageError("required package metadata missing")
    raw = members["manifest.json"]
    if len(raw) > MAX_MANIFEST_SIZE:
        raise PackageError("manifest exceeds size limit")
    try:
        manifest = json.loads(raw.decode("utf-8"), object_pairs_hook=_json_no_duplicates)
    except (UnicodeDecodeError, json.JSONDecodeError) as exc:
        raise PackageError(f"invalid manifest JSON: {exc}") from exc
    _validate_manifest(manifest)
    if raw != _canonical_json(manifest):
        raise PackageError("manifest is not canonical JSON")
    expected_manifest_hash = hashlib.sha256(raw).hexdigest().encode("ascii") + b"\n"
    if members["META/manifest.sha256"] != expected_manifest_hash:
        raise PackageError("manifest digest mismatch")
    signature_present = "META/manifest.ed25519" in members
    if signature_present and (manifest["signing_key_id"] is None or len(members["META/manifest.ed25519"]) != 64):
        raise PackageError("signature metadata/key identity is invalid")
    if not signature_present and manifest["signing_key_id"] is not None:
        raise PackageError("unsigned package must not claim a signing key")
    if not signature_present and not args.allow_unsigned_development:
        raise PackageError("unsigned package rejected; explicit development override required")
    allowed = {"manifest.json", "META/manifest.sha256", "META/manifest.ed25519"}
    inventory = {item["path"]: item for item in manifest["files"]}
    for name in members:
        if name in allowed:
            continue
        if name not in inventory:
            raise PackageError(f"unlisted package member: {name}")
    if set(members) - allowed != set(inventory):
        raise PackageError("payload inventory/archive contents differ")
    for name, item in inventory.items():
        data = members[name]
        if len(data) != item["size"] or hashlib.sha256(data).hexdigest() != item["sha256"]:
            raise PackageError(f"payload digest/size mismatch: {name}")
    entry_member_mode = member_modes[manifest["entry_point"]]
    if not (entry_member_mode & 0o111):
        raise PackageError("entry point archive member is not executable")
    _read_elf_bytes(members[manifest["entry_point"]])
    if signature_present:
        raise PackageError("signature present but native trust verification is not implemented by this host tool")
    print(f"valid unsigned development .pxapp: {manifest['id']} {manifest['version']} ({manifest['architecture']})")
    print("NOTE: this verifies package structure only; it does not install, authenticate a publisher, or prove runtime compatibility.")


def _read_elf_bytes(data: bytes) -> None:
    if len(data) < 64 or data[:4] != b"\x7fELF" or data[4:7] != bytes((2, 1, 1)):
        raise PackageError("entry point is not ELF64 little-endian")
    elf_type, machine = struct.unpack_from("<HH", data, 16)
    if elf_type != 2 or machine != 62:
        raise PackageError("entry point must be x86-64 ET_EXEC")


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    sub = parser.add_subparsers(dest="command", required=True)
    create = sub.add_parser("create", help="create an unsigned development .pxapp")
    create.add_argument("--binary", required=True)
    create.add_argument("--id", required=True)
    create.add_argument("--name", required=True)
    create.add_argument("--publisher", default="Prosenjit Adhikary")
    create.add_argument("--version", required=True)
    create.add_argument("--output", required=True)
    create.add_argument("--desktop-entry")
    create.add_argument("--icon")
    create.set_defaults(func=create_package)
    inspect = sub.add_parser("inspect", help="validate an unsigned development .pxapp")
    inspect.add_argument("package")
    inspect.add_argument("--allow-unsigned-development", action="store_true")
    inspect.set_defaults(func=inspect_package)
    args = parser.parse_args()
    try:
        args.func(args)
    except (PackageError, OSError, tarfile.TarError) as exc:
        print(f"pxapp: error: {exc}", file=sys.stderr)
        return 2
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
