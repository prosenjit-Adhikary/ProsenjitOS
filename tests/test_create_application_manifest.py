#!/usr/bin/env python3
"""Host tests for the offline native application manifest signing utility."""
from pathlib import Path
import hashlib
import shutil
import struct
import subprocess
import sys
import tempfile
import unittest

SCRIPT = Path(__file__).resolve().parents[1] / "scripts" / "create_application_manifest.py"


@unittest.skipUnless(shutil.which("openssl"), "OpenSSL required")
class ApplicationManifestToolTests(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp.cleanup)
        self.root = Path(self.temp.name)
        self.image = self.root / "app.elf"
        self.key = self.root / "app-publisher.pem"
        self.output = self.root / "application.manifest"
        self.payload = b"minimal native application ELF fixture for signing"
        self.image.write_bytes(self.payload)
        subprocess.run(
            ["openssl", "genpkey", "-algorithm", "ED25519", "-out", str(self.key)],
            check=True, capture_output=True,
        )
        der = self.root / "public.der"
        subprocess.run(
            ["openssl", "pkey", "-in", str(self.key), "-pubout", "-outform",
             "DER", "-out", str(der)], check=True, capture_output=True,
        )
        self.public_raw = der.read_bytes()[-32:]
        self.key_id = hashlib.sha256(self.public_raw).digest()[:16].hex()

    def run_tool(self, *extra, check=False):
        return subprocess.run(
            [sys.executable, str(SCRIPT), "--image", str(self.image),
             "--private-key", str(self.key), "--key-id", self.key_id,
             "--release-sequence", "9", "--output", str(self.output), *extra],
            text=True, capture_output=True, check=check,
        )

    def test_sign_and_verify_domain_separation(self):
        result = self.run_tool(check=True)
        manifest = self.output.read_bytes()
        self.assertEqual(len(manifest), 160)
        self.assertEqual(manifest[:8], b"PROSAPP\0")
        self.assertEqual(struct.unpack_from("<HHIHH", manifest, 8),
                         (1, 160, 160, 1, 0))
        self.assertEqual(struct.unpack_from("<QIIQ", manifest, 20),
                         (len(self.payload), 1, 0, 9))
        self.assertEqual(manifest[44:60], bytes.fromhex(self.key_id))
        self.assertEqual(manifest[60:92], hashlib.sha256(self.payload).digest())
        self.assertEqual(manifest[92:96], b"\0" * 4)
        self.assertEqual(len(manifest[96:]), 64)
        self.assertIn("locally verified", result.stdout)
        self.assertIn("never reuse the /init key", result.stdout)

        public = self.root / "public.pem"
        subprocess.run(
            ["openssl", "pkey", "-in", str(self.key), "-pubout", "-out", str(public)],
            check=True, capture_output=True,
        )
        app_message = self.root / "app-message"
        init_message = self.root / "init-message"
        signature = self.root / "signature"
        app_message.write_bytes(b"ProsenjitOS:application-manifest:v1\0" + manifest[:96])
        init_message.write_bytes(b"ProsenjitOS:init-manifest:v1\0" + manifest[:96])
        signature.write_bytes(manifest[96:])
        subprocess.run(
            ["openssl", "pkeyutl", "-verify", "-rawin", "-pubin", "-inkey",
             str(public), "-in", str(app_message), "-sigfile", str(signature)],
            check=True, capture_output=True,
        )
        wrong_domain = subprocess.run(
            ["openssl", "pkeyutl", "-verify", "-rawin", "-pubin", "-inkey",
             str(public), "-in", str(init_message), "-sigfile", str(signature)],
            capture_output=True,
        )
        self.assertNotEqual(wrong_domain.returncode, 0)

    def test_rejects_zero_key_id(self):
        result = self.run_tool("--key-id", "00" * 16)
        self.assertNotEqual(result.returncode, 0)
        self.assertFalse(self.output.exists())

    def test_rejects_unsupported_abi_versions(self):
        for args in (("--abi-major", "2"), ("--abi-minor", "1")):
            with self.subTest(args=args):
                result = self.run_tool(*args)
                self.assertNotEqual(result.returncode, 0)
                self.assertIn("supports ABI 1.0 only", result.stderr)
                self.assertFalse(self.output.exists())

    def test_rejects_key_id_not_bound_to_public_key(self):
        wrong_id = "00112233445566778899aabbccddeeff"
        if wrong_id == self.key_id:
            wrong_id = "ffeeddccbbaa99887766554433221100"
        result = self.run_tool("--key-id", wrong_id)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("key ID must equal", result.stderr)
        self.assertFalse(self.output.exists())

    def test_no_force_never_overwrites_existing_output(self):
        original = b"existing output must remain intact"
        self.output.write_bytes(original)
        result = self.run_tool()
        self.assertNotEqual(result.returncode, 0)
        self.assertEqual(self.output.read_bytes(), original)

    def test_force_replaces_existing_output_atomically(self):
        self.output.write_bytes(b"old")
        result = self.run_tool("--force")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(len(self.output.read_bytes()), 160)


if __name__ == "__main__":
    unittest.main()
