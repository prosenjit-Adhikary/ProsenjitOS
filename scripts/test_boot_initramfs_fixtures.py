#!/usr/bin/env python3
"""Host-side structural tests for initramfs trust-chain fixtures."""

from create_boot_test_initramfs import VARIANTS, build_archive, parse_newc, validate_newc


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
            assert entries["init.manifest"] == b"NOTINIT!"
        elif variant == "digest-mismatch":
            assert len(entries["init.manifest"]) == 160
        else:
            assert len(entries["init.manifest"]) == 160
    print("Initramfs trust-chain fixture tests passed (unknown key, missing manifest, malformed manifest, digest mismatch).")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
