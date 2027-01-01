#!/usr/bin/env python3
"""Host tests for the offline v2 init-manifest signing utility."""
from pathlib import Path
import hashlib
import shutil
import struct
import subprocess
import sys
import tempfile
import unittest

SCRIPT = Path(__file__).resolve().parents[1] / "scripts" / "create_init_manifest.py"
DOMAIN = b"ProsenjitOS:execution-manifest:v2:INIT_IMAGE\0"
ARTIFACT_ID = "50524f53454e4a49544f53494e495401"


if shutil.which("openssl") is None:
    raise RuntimeError("OpenSSL is required for the init manifest signing tests")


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
        public_der = der.read_bytes()
        self.public_raw = public_der[-32:]
        self.key_id = hashlib.sha256(self.public_raw).digest()[:16].hex()

    def command(self, *extra, include_artifact=True):
        args = [
            sys.executable, str(SCRIPT),
            "--image", str(self.image),
            "--private-key", str(self.key),
            "--key-id", self.key_id,
            "--release-sequence", "7",
            "--held-capabilities", "0x3",
            "--syscalls", "0x9",
            "--output", str(self.output),
        ]
        if include_artifact:
            args.extend(["--artifact-id", ARTIFACT_ID])
        args.extend(extra)
        return args

    def run_tool(self, *extra, check=False, include_artifact=True):
        return subprocess.run(
            self.command(*extra, include_artifact=include_artifact),
            text=True, capture_output=True, check=check,
        )

    def test_sign_and_verify_v2(self):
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
        self.assertEqual(manifest[92:108], bytes.fromhex(ARTIFACT_ID))
        self.assertEqual(struct.unpack_from("<QQ", manifest, 108), (3, 9))
        self.assertEqual(manifest[124:128], b"\0" * 4)
        self.assertEqual(len(manifest[128:]), 64)
        self.assertIn("locally verified", result.stdout)
        self.assertIn("192-byte v2", result.stdout)

        message = self.root / "message"
        signature = self.root / "signature"
        public = self.root / "public.pem"
        message.write_bytes(DOMAIN + manifest[:128])
        signature.write_bytes(manifest[128:])
        subprocess.run(
            ["openssl", "pkey", "-in", str(self.key), "-pubout", "-out", str(public)],
            check=True, capture_output=True,
        )
        subprocess.run(
            ["openssl", "pkeyutl", "-verify", "-rawin", "-pubin",
             "-inkey", str(public), "-in", str(message),
             "-sigfile", str(signature)],
            check=True, capture_output=True,
        )

    def test_sign_native_app_uses_separate_purpose_domain(self):
        result = self.run_tool("--purpose", "NATIVE_APP", check=True)
        manifest = self.output.read_bytes()
        self.assertEqual(struct.unpack_from("<H", manifest, 18)[0], 2)
        message = self.root / "native-app-message"
        signature = self.root / "native-app-signature"
        public = self.root / "native-app-public.pem"
        message.write_bytes(
            b"ProsenjitOS:execution-manifest:v2:NATIVE_APP\\0" +
            manifest[:128]
        )
        signature.write_bytes(manifest[128:])
        subprocess.run(
            ["openssl", "pkey", "-in", str(self.key), "-pubout",
             "-out", str(public)], check=True, capture_output=True,
        )
        subprocess.run(
            ["openssl", "pkeyutl", "-verify", "-rawin", "-pubin",
             "-inkey", str(public), "-in", str(message),
             "-sigfile", str(signature)],
            check=True, capture_output=True,
        )
        self.assertIn("locally verified", result.stdout)
        self.assertEqual(len(manifest), 192)

    def test_rejects_missing_artifact_id(self):
        result = self.run_tool(include_artifact=False)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("--artifact-id", result.stderr)
        self.assertFalse(self.output.exists())

    def test_rejects_zero_key_id(self):
        result = self.run_tool("--key-id", "00" * 16)
        self.assertNotEqual(result.returncode, 0)
        self.assertFalse(self.output.exists())

    def test_rejects_zero_or_malformed_artifact_id(self):
        for value in ("00" * 16, "abcd", "zz" * 16):
            with self.subTest(value=value):
                result = self.run_tool("--artifact-id", value)
                self.assertNotEqual(result.returncode, 0)
                self.assertFalse(self.output.exists())

    def test_rejects_out_of_range_request_masks(self):
        for option, value in (
            ("--held-capabilities", "-1"),
            ("--held-capabilities", "0x10000000000000000"),
            ("--syscalls", "-1"),
            ("--syscalls", "0x10000000000000000"),
        ):
            with self.subTest(option=option, value=value):
                result = self.run_tool(option, value)
                self.assertNotEqual(result.returncode, 0)
                self.assertFalse(self.output.exists())

    def test_rejects_zero_release_sequence(self):
        result = self.run_tool("--release-sequence", "0")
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

    def test_existing_fixed_tmp_is_never_removed(self):
        fixed_tmp = self.root / "init.manifest.tmp"
        sentinel = b"caller-owned temporary file"
        fixed_tmp.write_bytes(sentinel)
        result = self.run_tool()
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(fixed_tmp.read_bytes(), sentinel)
        self.assertEqual(len(self.output.read_bytes()), 192)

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
