#!/usr/bin/env python3
"""Host tests for the offline NATIVE_APP execution-manifest v2 signing utility."""
from pathlib import Path
import hashlib
import shutil
import struct
import subprocess
import sys
import tempfile
import unittest

SCRIPT = Path(__file__).resolve().parents[1] / "scripts" / "create_application_manifest.py"
ARTIFACT_ID = "50524f53454e4a49544f534e41505001"
DOMAIN = b"ProsenjitOS:execution-manifest:v2:NATIVE_APP\0"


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
             "--artifact-id", ARTIFACT_ID, "--release-sequence", "9",
             "--held-capabilities", "0x3", "--syscalls", "0x9",
             "--output", str(self.output), *extra],
            text=True, capture_output=True, check=check,
        )

    def test_sign_and_verify_purpose_separated_v2(self):
        result = self.run_tool(check=True)
        manifest = self.output.read_bytes()
        self.assertEqual(len(manifest), 192)
        self.assertEqual(manifest[:8], b"PROSINIT")
        self.assertEqual(struct.unpack_from("<HHIHH", manifest, 8),
                         (2, 192, 192, 1, 2))
        self.assertEqual(struct.unpack_from("<QIIQ", manifest, 20),
                         (len(self.payload), 1, 0, 9))
        self.assertEqual(manifest[44:60], bytes.fromhex(self.key_id))
        self.assertEqual(manifest[60:92], hashlib.sha256(self.payload).digest())
        self.assertEqual(manifest[92:108], bytes.fromhex(ARTIFACT_ID))
        self.assertEqual(struct.unpack_from("<QQ", manifest, 108), (3, 9))
        self.assertEqual(manifest[124:128], b"\0" * 4)
        self.assertEqual(len(manifest[128:]), 64)
        self.assertIn("locally verified", result.stdout)
        self.assertIn("192-byte", result.stdout)

        public = self.root / "public.pem"
        subprocess.run(
            ["openssl", "pkey", "-in", str(self.key), "-pubout", "-out", str(public)],
            check=True, capture_output=True,
        )
        native_app_message = self.root / "native-app-message"
        init_message = self.root / "init-message"
        signature = self.root / "signature"
        native_app_message.write_bytes(DOMAIN + manifest[:128])
        init_message.write_bytes(
            b"ProsenjitOS:execution-manifest:v2:INIT_IMAGE\0" + manifest[:128]
        )
        signature.write_bytes(manifest[128:])
        subprocess.run(
            ["openssl", "pkeyutl", "-verify", "-rawin", "-pubin", "-inkey",
             str(public), "-in", str(native_app_message), "-sigfile", str(signature)],
            check=True, capture_output=True,
        )
        wrong_domain = subprocess.run(
            ["openssl", "pkeyutl", "-verify", "-rawin", "-pubin", "-inkey",
             str(public), "-in", str(init_message), "-sigfile", str(signature)],
            capture_output=True,
        )
        self.assertNotEqual(wrong_domain.returncode, 0)

    def test_rejects_missing_or_malformed_artifact_identity(self):
        for artifact in ("00" * 16, "abcd", "zz" * 16):
            with self.subTest(artifact=artifact):
                result = self.run_tool("--artifact-id", artifact)
                self.assertNotEqual(result.returncode, 0)
                self.assertFalse(self.output.exists())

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

    def test_rejects_unknown_abi_capability_and_syscall_bits(self):
        for option, value in (("--held-capabilities", "0x40"),
                              ("--syscalls", "0x8000000000000000")):
            with self.subTest(option=option, value=value):
                result = self.run_tool(option, value)
                self.assertNotEqual(result.returncode, 0)
                self.assertIn("unknown ABI bits", result.stderr)
                self.assertFalse(self.output.exists())

    def test_rejects_out_of_range_capability_masks(self):
        for option, value in (("--held-capabilities", "-1"),
                              ("--held-capabilities", "0x10000000000000000"),
                              ("--syscalls", "-1"),
                              ("--syscalls", "0x10000000000000000")):
            with self.subTest(option=option, value=value):
                result = self.run_tool(option, value)
                self.assertNotEqual(result.returncode, 0)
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
        self.assertEqual(len(self.output.read_bytes()), 192)


if __name__ == "__main__":
    unittest.main()
