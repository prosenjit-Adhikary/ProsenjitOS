#!/usr/bin/env python3
"""Host tests for the offline init manifest signing utility."""
from pathlib import Path
import hashlib
import shutil
import struct
import subprocess
import sys
import tempfile
import unittest

SCRIPT = Path(__file__).resolve().parents[1] / "scripts" / "create_init_manifest.py"


@unittest.skipUnless(shutil.which("openssl"), "OpenSSL required")
class ManifestToolTests(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp.cleanup)
        self.root = Path(self.temp.name)
        self.image = self.root / "init.elf"
        self.key = self.root / "owner.pem"
        self.output = self.root / "init.manifest"
        self.payload = b"minimal ELF fixture bytes for offline signing test"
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
             "--artifact-id", "50524f53454e4a49544f53494e495401",
             "--held-capabilities", "0x03", "--syscalls", "0x09",
             "--release-sequence", "7",
             "--output", str(self.output), *extra],
            text=True, capture_output=True, check=check,
        )

    def test_sign_and_verify(self):
        result = self.run_tool(check=True)
        manifest = self.output.read_bytes()
        self.assertEqual(len(manifest), 192)
        self.assertEqual(manifest[:8], b"PROSINIT")
        self.assertEqual(struct.unpack_from("<HHIHH", manifest, 8),
                         (2, 192, 192, 1, 1))
        self.assertEqual(struct.unpack_from("<QIIQ", manifest, 20),
                         (len(self.payload), 1, 0, 7))
        self.assertEqual(manifest[44:60], bytes.fromhex(self.key_id))
        self.assertEqual(manifest[60:92], hashlib.sha256(self.payload).digest())
        self.assertEqual(manifest[92:108], bytes.fromhex("50524f53454e4a49544f53494e495401"))
        self.assertEqual(struct.unpack_from("<QQ", manifest, 108), (0x03, 0x09))
        self.assertEqual(manifest[124:128], b"\0" * 4)
        self.assertEqual(len(manifest[128:]), 64)
        self.assertIn("locally verified", result.stdout)

        message = self.root / "message"
        signature = self.root / "signature"
        public = self.root / "public.pem"
        message.write_bytes(
            b"ProsenjitOS:execution-manifest:v2:INIT_IMAGE\0" + manifest[:128]
        )
        signature.write_bytes(manifest[128:])
        subprocess.run(["openssl", "pkey", "-in", str(self.key),
                        "-pubout", "-out", str(public)], check=True, capture_output=True)
        subprocess.run(["openssl", "pkeyutl", "-verify", "-rawin", "-pubin",
                        "-inkey", str(public), "-in", str(message),
                        "-sigfile", str(signature)], check=True, capture_output=True)

        # N-04: changing any signed authority field invalidates the signature.
        tampered_message = self.root / "tampered-message"
        tampered_prefix = bytearray(manifest[:128])
        tampered_prefix[108] ^= 0x01
        tampered_message.write_bytes(
            b"ProsenjitOS:execution-manifest:v2:INIT_IMAGE\\0" +
            bytes(tampered_prefix)
        )
        tampered = subprocess.run(
            ["openssl", "pkeyutl", "-verify", "-rawin", "-pubin",
             "-inkey", str(public), "-in", str(tampered_message),
             "-sigfile", str(signature)], capture_output=True,
        )
        self.assertNotEqual(tampered.returncode, 0)

        tampered_signature = self.root / "tampered-signature"
        damaged = bytearray(manifest[128:])
        damaged[0] ^= 0x80
        tampered_signature.write_bytes(damaged)
        tampered = subprocess.run(
            ["openssl", "pkeyutl", "-verify", "-rawin", "-pubin",
             "-inkey", str(public), "-in", str(message),
             "-sigfile", str(tampered_signature)], capture_output=True,
        )
        self.assertNotEqual(tampered.returncode, 0)

    def test_rejects_zero_artifact_id(self):
        result = self.run_tool("--artifact-id", "00" * 16)
        self.assertNotEqual(result.returncode, 0)
        self.assertFalse(self.output.exists())

    def test_rejects_unknown_authority_bits(self):
        for option, value in (("--held-capabilities", "0x40"),
                              ("--syscalls", "0x100")):
            with self.subTest(option=option):
                result = self.run_tool(option, value)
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
        wrong_id = "50524f53454e4a49544f53494e495401"
        if wrong_id == self.key_id:
            wrong_id = "ffeeddccbbaa99887766554433221100"
        result = self.run_tool("--key-id", wrong_id)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("key ID must equal", result.stderr)
        self.assertFalse(self.output.exists())

    def test_existing_fixed_tmp_is_never_removed(self):
        fixed_tmp = self.root / "init.manifest.tmp"
        sentinel = b"caller-owned temporary file"
        fixed_tmp.write_bytes(sentinel)
        result = self.run_tool()
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(fixed_tmp.read_bytes(), sentinel)
        self.assertEqual(len(self.output.read_bytes()), 192)

    def test_no_force_never_overwrites_racing_or_existing_output(self):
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
