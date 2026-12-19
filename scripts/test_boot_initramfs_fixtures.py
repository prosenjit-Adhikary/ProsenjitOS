#!/usr/bin/env python3
"""Host-side structural tests for initramfs archive fixtures."""

import hashlib
import struct

from create_boot_test_initramfs import VARIANTS, build_archive, parse_newc, validate_newc


def assert_manifest_binding(variant: str, manifest: bytes, image: bytes) -> None:
    assert len(manifest) == 160
    assert manifest[:8] == b"PROSINIT"
    image_bytes = struct.unpack_from("<Q", manifest, 20)[0]
    assert image_bytes == len(image)
    recorded_digest = manifest[60:92]
    actual_digest = hashlib.sha256(image).digest()
    if variant == "digest-mismatch":
        assert recorded_digest != actual_digest, (
            "digest-mismatch fixture must contain a digest different from /init"
        )
    else:
        assert recorded_digest == actual_digest, (
            f"{variant} fixture must bind the manifest to the exact /init image"
        )


def main() -> int:
    for variant in VARIANTS:
        archive = build_archive(variant)
        validate_newc(archive, variant)
        entries = parse_newc(archive)
        assert "init" in entries
        assert "etc/prosenjitos-boot-handoff.txt" in entries

        if variant == "missing-manifest":
            assert "init.manifest" not in entries
        elif variant == "malformed-manifest":
            manifest = entries["init.manifest"]
            assert manifest == b"NOTINIT!"
            assert len(manifest) != 160
            assert manifest[:8] != b"PROSINIT"
        else:
            assert_manifest_binding(variant, entries["init.manifest"],
                                    entries["init"])
            if variant == "unknown-key":
                assert any(entries["init.manifest"][44:60]), (
                    "unknown-key fixture must use a nonzero key ID"
                )

    print(
        "Initramfs archive fixture structure tests passed "
        "(unknown key metadata, missing manifest, malformed manifest, digest mismatch)."
    )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
