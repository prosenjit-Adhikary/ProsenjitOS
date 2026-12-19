#!/usr/bin/env python3
"""Create deterministic newc initramfs fixtures for init trust-chain tests."""

from pathlib import Path
import argparse
import hashlib
import struct


VARIANTS = ("unknown-key", "missing-manifest", "malformed-manifest",
            "digest-mismatch")


def append_newc_entry(output: bytearray, inode: int, name: str,
                      mode: int, data: bytes) -> None:
    encoded_name = name.encode("ascii") + b"\0"
    fields = (
        inode, mode, 0, 0, 1, 0, len(data),
        0, 0, 0, 0, len(encoded_name), 0,
    )
    output.extend(b"070701")
    output.extend("".join(f"{field:08x}" for field in fields).encode("ascii"))
    output.extend(encoded_name)
    output.extend(b"\0" * ((-len(output)) % 4))
    output.extend(data)
    output.extend(b"\0" * ((-len(output)) % 4))


def parse_newc(archive: bytes) -> dict[str, bytes]:
    cursor = 0
    entries = {}
    while cursor + 110 <= len(archive):
        header = archive[cursor:cursor + 110]
        if header[:6] != b"070701":
            raise ValueError("invalid newc header")
        fields = [int(header[6 + i * 8:14 + i * 8], 16)
                  for i in range(13)]
        file_size = fields[6]
        name_size = fields[11]
        cursor += 110
        if name_size == 0 or cursor + name_size > len(archive):
            raise ValueError("invalid name length")
        name_bytes = archive[cursor:cursor + name_size]
        if name_bytes[-1:] != b"\0":
            raise ValueError("name is not NUL terminated")
        name = name_bytes[:-1].decode("ascii")
        cursor = (cursor + name_size + 3) & ~3
        if cursor + file_size > len(archive):
            raise ValueError("entry data exceeds archive bounds")
        data = archive[cursor:cursor + file_size]
        cursor = (cursor + file_size + 3) & ~3
        if name == "TRAILER!!!":
            if file_size != 0 or cursor != len(archive):
                raise ValueError("invalid trailer or trailing archive data")
            return entries
        if name in entries:
            raise ValueError(f"duplicate archive entry: {name}")
        entries[name] = data
    raise ValueError("missing newc trailer")


def validate_newc(archive: bytes, variant: str) -> None:
    if variant not in VARIANTS:
        raise ValueError("unknown fixture variant")
    entries = parse_newc(archive)
    required = {"etc", "etc/prosenjitos-boot-handoff.txt", "init"}
    if not required.issubset(entries):
        raise ValueError("fixture is missing a required handoff entry")
    has_manifest = "init.manifest" in entries
    if variant == "missing-manifest":
        if has_manifest:
            raise ValueError("missing-manifest fixture unexpectedly has a manifest")
    elif not has_manifest:
        raise ValueError("fixture is missing init.manifest")
    elif variant == "malformed-manifest":
        if entries["init.manifest"] != b"NOTINIT!":
            raise ValueError("malformed-manifest fixture content changed unexpectedly")
    else:
        manifest = entries["init.manifest"]
        if len(manifest) != 160:
            raise ValueError("canonical-manifest fixture has an invalid length")
        if manifest[:8] != b"PROSINIT":
            raise ValueError("canonical-manifest fixture has invalid magic")
        version, header_bytes, total_bytes, algorithm, reserved = struct.unpack_from(
            "<HHIHH", manifest, 8,
        )
        if (version, header_bytes, total_bytes, algorithm, reserved) != (
            1, 160, 160, 1, 0,
        ):
            raise ValueError("canonical-manifest fixture header is not canonical")
        image_bytes, abi_major, _abi_minor, release_sequence = struct.unpack_from(
            "<QIIQ", manifest, 20,
        )
        if (image_bytes != len(entries["init"]) or abi_major == 0 or
                release_sequence == 0 or manifest[44:60] == b"\\0" * 16):
            raise ValueError("canonical-manifest fixture identity is invalid")
        digest_matches = manifest[60:92] == hashlib.sha256(
            entries["init"],
        ).digest()
        if variant == "unknown-key" and not digest_matches:
            raise ValueError("unknown-key fixture must have a matching image digest")
        if variant == "digest-mismatch" and digest_matches:
            raise ValueError("digest-mismatch fixture unexpectedly matches the image")


def build_archive(variant: str = "unknown-key") -> bytes:
    if variant not in VARIANTS:
        raise ValueError(f"unsupported fixture variant: {variant}")
    archive = bytearray()
    append_newc_entry(archive, 1, "etc", 0o040755, b"")
    append_newc_entry(
        archive, 2, "etc/prosenjitos-boot-handoff.txt", 0o100644,
        b"ProsenjitOS GRUB initramfs module handoff test.\n",
    )
    # Minimal ELF64 image used only by the negative init trust-chain test.
    elf_header = struct.pack(
        "<16sHHIQQQIHHHHHH",
        b"\x7fELF\x02\x01\x01" + b"\0" * 9,
        2, 62, 1, 0x0000008000000000, 64, 0, 0,
        64, 56, 1, 0, 0, 0,
    )
    program_header = struct.pack(
        "<IIQQQQQQ", 1, 5, 4096, 0x0000008000000000, 0,
        2, 4096, 4096,
    )
    init_image = elf_header + program_header
    init_image += b"\0" * (4096 - len(init_image)) + b"\x90\xc3"
    append_newc_entry(archive, 3, "init", 0o100755, init_image)

    if variant != "missing-manifest":
        if variant == "malformed-manifest":
            manifest = b"NOTINIT!"
        else:
            # Canonical 160-byte v1 manifest with a nonzero unknown key ID.
            manifest_bytes = bytearray(160)
            manifest_bytes[0:8] = b"PROSINIT"
            struct.pack_into("<HHIHH", manifest_bytes, 8, 1, 160, 160, 1, 0)
            struct.pack_into("<QIIQ", manifest_bytes, 20,
                             len(init_image), 1, 0, 1)
            manifest_bytes[44] = 1
            manifest_bytes[60:92] = hashlib.sha256(init_image).digest()
            if variant == "digest-mismatch":
                manifest_bytes[60] ^= 0x80
            # Signature remains zero; the empty production trust store rejects
            # the nonzero key ID before any signature can authorize execution.
            manifest = bytes(manifest_bytes)
        append_newc_entry(archive, 4, "init.manifest", 0o100644, manifest)

    append_newc_entry(archive, 5, "TRAILER!!!", 0, b"")
    result = bytes(archive)
    validate_newc(result, variant)
    return result


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("output", type=Path)
    parser.add_argument("--variant", choices=VARIANTS, default="unknown-key")
    args = parser.parse_args()
    archive = build_archive(args.variant)
    args.output.parent.mkdir(parents=True, exist_ok=True)
    args.output.write_bytes(archive)
    print(f"Created and validated {args.variant} initramfs fixture: {args.output}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
