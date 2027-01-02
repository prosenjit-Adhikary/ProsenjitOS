#!/usr/bin/env python3
"""Host tests for embedding NATIVE_APP v2 execution manifests in .pxapp files."""
import hashlib
import json
from pathlib import Path
import struct
import subprocess
import sys
import tarfile
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
BUILDER = ROOT / "scripts" / "pxpkg_build.py"
MAGIC = b"PROSINIT"
DOMAIN = b"ProsenjitOS:execution-manifest:v2:NATIVE_APP\0"


class PackageExecutionManifestTests(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        self.root = Path(self.tmp.name)
        self.binary = self.root / "app.elf"
        self.binary.write_bytes(b"test ELF bytes; exact-byte binding fixture")
        self.pkg_key = self.root / "package.pem"
        subprocess.run(["openssl", "genpkey", "-algorithm", "ed25519",
                        "-out", str(self.pkg_key)], check=True, capture_output=True)
        self.app_key = self.root / "application.pem"
        subprocess.run(["openssl", "genpkey", "-algorithm", "ed25519",
                        "-out", str(self.app_key)], check=True, capture_output=True)
        der = self.root / "application.der"
        subprocess.run(["openssl", "pkey", "-in", str(self.app_key), "-pubout",
                        "-outform", "DER", "-out", str(der)], check=True,
                       capture_output=True)
        key_id = hashlib.sha256(der.read_bytes()[-32:]).digest()[:16]
        prefix = bytearray(128)
        prefix[:8] = MAGIC
        struct.pack_into("<HHIHH", prefix, 8, 2, 192, 192, 1, 2)
        struct.pack_into("<QIIQ", prefix, 20, self.binary.stat().st_size, 1, 0, 1)
        prefix[44:60] = key_id
        prefix[60:92] = hashlib.sha256(self.binary.read_bytes()).digest()
        prefix[92:108] = bytes.fromhex("50524f53454e4a49544f534e41505001")
        message = self.root / "message"
        signature = self.root / "signature"
        message.write_bytes(DOMAIN + prefix)
        subprocess.run(["openssl", "pkeyutl", "-sign", "-rawin", "-inkey",
                        str(self.app_key), "-in", str(message), "-out",
                        str(signature)], check=True, capture_output=True)
        self.manifest = self.root / "application.manifest"
        self.manifest.write_bytes(bytes(prefix) + signature.read_bytes())
        self.output = self.root / "app.pxapp"

    def build(self, manifest=None, extra_file=None, extra_path="meta/application.manifest"):
        args = [sys.executable, str(BUILDER), "build", "--id", "com.test.app",
                "--name", "Test App", "--publisher", "Test", "--version", "1.0.0",
                "--binary", str(self.binary), "--key", str(self.pkg_key),
                "--output", str(self.output)]
        if manifest is not None:
            args += ["--application-manifest", str(manifest)]
        if extra_file is not None:
            args += ["--file", extra_path + "=" + str(extra_file)]
        return subprocess.run(args, text=True, capture_output=True)

    def test_manifest_is_inventoried_as_non_executable_payload(self):
        result = self.build(self.manifest)
        self.assertEqual(result.returncode, 0, result.stderr)
        with tarfile.open(self.output, "r:") as archive:
            raw = archive.extractfile("payload/meta/application.manifest").read()
            package_manifest = json.load(archive.extractfile("manifest.json"))
        self.assertEqual(raw, self.manifest.read_bytes())
        files = {item["path"]: item for item in package_manifest["files"]}
        self.assertEqual(files["payload/meta/application.manifest"]["size"], 192)
        self.assertEqual(files["payload/meta/application.manifest"]["sha256"],
                         hashlib.sha256(raw).hexdigest())
        self.assertEqual(package_manifest["entry_point"],
                         "payload/bin/" + self.binary.name)

    def test_rejects_manifest_bound_to_different_image(self):
        raw = bytearray(self.manifest.read_bytes())
        raw[60] ^= 0x80
        bad = self.root / "wrong-image.manifest"
        bad.write_bytes(raw)
        result = self.build(bad)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("does not bind the exact package executable", result.stderr)
        self.assertFalse(self.output.exists())

    def test_rejects_init_purpose_or_legacy_manifest(self):
        for offset, value in ((18, 1), (8, 1)):
            raw = bytearray(self.manifest.read_bytes())
            raw[offset] = value
            bad = self.root / f"bad-{offset}.manifest"
            bad.write_bytes(raw)
            result = self.build(bad)
            self.assertNotEqual(result.returncode, 0)
            self.assertFalse(self.output.exists())

    def test_rejects_payload_override_of_execution_manifest(self):
        other = self.root / "other.manifest"
        other.write_bytes(b"attacker-controlled replacement")
        result = self.build(self.manifest, other)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("duplicate payload path", result.stderr)
        self.assertFalse(self.output.exists())

    def test_streams_payload_larger_than_former_kernel_file_limit(self):
        large = self.root / "large.bin"
        chunk = bytes((i * 13 + 7) & 255 for i in range(1024 * 1024))
        with large.open("wb") as output:
            output.write(chunk)
            output.write(chunk)
        result = self.build(extra_file=large, extra_path="assets/large.bin")
        self.assertEqual(result.returncode, 0, result.stderr)
        with tarfile.open(self.output, "r:") as archive:
            payload = archive.extractfile("payload/assets/large.bin")
            digest = hashlib.sha256()
            size = 0
            while True:
                data = payload.read(64 * 1024)
                if not data:
                    break
                digest.update(data)
                size += len(data)
            package_manifest = json.load(archive.extractfile("manifest.json"))
        self.assertEqual(size, 2 * 1024 * 1024)
        record = next(item for item in package_manifest["files"]
                      if item["path"] == "payload/assets/large.bin")
        self.assertEqual(record["size"], size)
        self.assertEqual(record["sha256"], digest.hexdigest())

    def test_rejects_truncated_manifest(self):
        bad = self.root / "short.manifest"
        bad.write_bytes(self.manifest.read_bytes()[:-1])
        result = self.build(bad)
        self.assertNotEqual(result.returncode, 0)
        self.assertFalse(self.output.exists())


if __name__ == "__main__":
    unittest.main()
