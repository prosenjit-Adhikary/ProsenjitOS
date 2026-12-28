#!/usr/bin/env python3
import hashlib
import json
import os
import struct
import subprocess
import sys
import tarfile
import tempfile
import unittest
from pathlib import Path

TOOL = Path(__file__).with_name("pxapp_tool.py")


def fake_elf():
    data = bytearray(64)
    data[:7] = b"\x7fELF" + bytes((2, 1, 1))
    struct.pack_into("<HH", data, 16, 2, 62)
    return bytes(data)


class PxappToolTests(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.root = Path(self.temp.name)
        self.binary = self.root / "folder-sync"
        self.binary.write_bytes(fake_elf())
        self.package = self.root / "Folder-Sync.pxapp"

    def tearDown(self):
        self.temp.cleanup()

    def run_tool(self, *args):
        return subprocess.run([sys.executable, str(TOOL), *map(str, args)],
                              capture_output=True, text=True)

    def create(self):
        return self.run_tool("create", "--binary", self.binary, "--id",
                             "com.prosenjit.folder-sync", "--name",
                             "Folder Sync", "--version", "1.3.1",
                             "--output", self.package)

    def test_create_then_explicit_dev_inspect(self):
        created = self.create()
        self.assertEqual(created.returncode, 0, created.stderr)
        rejected = self.run_tool("inspect", self.package)
        self.assertEqual(rejected.returncode, 2)
        self.assertIn("unsigned package rejected", rejected.stderr)
        accepted = self.run_tool("inspect", self.package,
                                 "--allow-unsigned-development")
        self.assertEqual(accepted.returncode, 0, accepted.stderr)
        self.assertIn("valid unsigned development", accepted.stdout)

    def test_reject_non_elf_and_wrong_arch(self):
        self.binary.write_bytes(b"not elf")
        result = self.create()
        self.assertEqual(result.returncode, 2)
        self.binary.write_bytes(fake_elf())
        data = bytearray(fake_elf())
        struct.pack_into("<H", data, 18, 3)
        self.binary.write_bytes(data)
        result = self.create()
        self.assertEqual(result.returncode, 2)

    def test_reject_archive_path_traversal(self):
        manifest = {
            "format": "prosenjitos-pxapp", "format_version": 1,
            "id": "com.prosenjit.test", "name": "Test", "version": "1.0.0",
            "architecture": "x86_64", "abi": "prosenjitos-native-1",
            "entry_point": "payload/bin/test", "dependencies": [],
            "permissions": [], "files": [{"path": "payload/bin/test", "size": 64,
            "sha256": hashlib.sha256(fake_elf()).hexdigest()}]
        }
        raw = (json.dumps(manifest, sort_keys=True, separators=(",", ":")) + "\n").encode()
        with tarfile.open(self.package, "w", format=tarfile.USTAR_FORMAT) as tar:
            for name, payload in [
                ("manifest.json", raw),
                ("META/manifest.sha256", (hashlib.sha256(raw).hexdigest() + "\n").encode()),
                ("../escape", b"x"),
                ("payload/bin/test", fake_elf()),
            ]:
                import io
                info = tarfile.TarInfo(name)
                info.size = len(payload)
                tar.addfile(info, io.BytesIO(payload))
        result = self.run_tool("inspect", self.package,
                               "--allow-unsigned-development")
        self.assertEqual(result.returncode, 2)
        self.assertIn("unsafe package path", result.stderr)

    def test_reject_payload_digest_tampering(self):
        self.assertEqual(self.create().returncode, 0)
        replacement = self.root / "tampered.pxapp"
        with tarfile.open(self.package, "r:") as source, tarfile.open(
                replacement, "w", format=tarfile.USTAR_FORMAT) as target:
            import io
            for member in source:
                payload = source.extractfile(member).read()
                if member.name == "payload/bin/folder-sync":
                    payload = b"X" * len(payload)
                info = tarfile.TarInfo(member.name)
                info.size = len(payload)
                info.mode = member.mode
                target.addfile(info, io.BytesIO(payload))
        result = self.run_tool("inspect", replacement,
                               "--allow-unsigned-development")
        self.assertEqual(result.returncode, 2)
        self.assertIn("digest/size mismatch", result.stderr)

    def test_reject_duplicate_manifest_json_keys(self):
        self.assertEqual(self.create().returncode, 0)
        duplicate = self.root / "duplicate.pxapp"
        with tarfile.open(self.package, "r:") as source, tarfile.open(
                duplicate, "w", format=tarfile.USTAR_FORMAT) as target:
            import io
            for member in source:
                payload = source.extractfile(member).read()
                if member.name == "manifest.json":
                    payload = payload.replace(b'"name":"Folder Sync"',
                                               b'"name":"Folder Sync","name":"forged"')
                info = tarfile.TarInfo(member.name)
                info.size = len(payload)
                target.addfile(info, io.BytesIO(payload))
        result = self.run_tool("inspect", duplicate,
                               "--allow-unsigned-development")
        self.assertEqual(result.returncode, 2)
        self.assertIn("duplicate JSON key", result.stderr)


if __name__ == "__main__":
    unittest.main()
