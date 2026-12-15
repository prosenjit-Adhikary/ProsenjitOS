#!/usr/bin/env python3
"""Create a deterministic, minimal newc initramfs used by the GRUB handoff test."""

from pathlib import Path
import struct
import sys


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


def validate_newc(archive: bytes) -> None:
    cursor = 0
    names = []
    while cursor + 110 <= len(archive):
        header = archive[cursor:cursor + 110]
        if header[:6] != b"070701":
            raise SystemExit("initramfs fixture has an invalid newc header")
        fields = [int(header[6 + i * 8:14 + i * 8], 16) for i in range(13)]
        file_size = fields[6]
        name_size = fields[11]
        cursor += 110
        if name_size == 0 or cursor + name_size > len(archive):
            raise SystemExit("initramfs fixture has an invalid name length")
        name_bytes = archive[cursor:cursor + name_size]
        if name_bytes[-1:] != b"\0":
            raise SystemExit("initramfs fixture name is not NUL terminated")
        names.append(name_bytes[:-1].decode("ascii"))
        cursor += name_size
        cursor = (cursor + 3) & ~3
        if cursor + file_size > len(archive):
            raise SystemExit("initramfs fixture data exceeds archive bounds")
        cursor += file_size
        cursor = (cursor + 3) & ~3
        if names[-1] == "TRAILER!!!":
            if cursor != len(archive):
                raise SystemExit("initramfs fixture has trailing data after trailer")
            break
    if not names or names[-1] != "TRAILER!!!":
        raise SystemExit("initramfs fixture is missing the newc trailer")
    if "etc/prosenjitos-boot-handoff.txt" not in names:
        raise SystemExit("initramfs fixture is missing its handoff marker")


def main() -> int:
    if len(sys.argv) != 2:
        raise SystemExit("usage: create_boot_test_initramfs.py OUTPUT")
    archive = bytearray()
    append_newc_entry(archive, 1, "etc", 0o040755, b"")
    append_newc_entry(
        archive, 2, "etc/prosenjitos-boot-handoff.txt", 0o100644,
        b"ProsenjitOS GRUB initramfs module handoff test.\n",
    )
    append_newc_entry(archive, 3, "TRAILER!!!", 0, b"")
    validate_newc(bytes(archive))
    output = Path(sys.argv[1])
    output.parent.mkdir(parents=True, exist_ok=True)
    output.write_bytes(archive)
    print(f"Created and validated GRUB initramfs handoff fixture: {output}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
