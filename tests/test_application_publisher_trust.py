#!/usr/bin/env python3
"""Regression test for the sole owner-provisioned application publisher key."""
from pathlib import Path
import hashlib
import re
import unittest

ROOT = Path(__file__).resolve().parents[1]
SOURCE = ROOT / "kernel" / "init_manifest.c"
EXPECTED_KEY_ID = bytes.fromhex("949ecf909f6c486479ec9f3bc10658d2")
EXPECTED_PUBLIC_KEY = bytes.fromhex(
    "4de66a78f10f70b39b9c824addc19ae2"
    "1267160343e918c76d8566b17229b5d5"
)


class ApplicationPublisherTrustTests(unittest.TestCase):
    def test_exactly_one_owner_key_is_provisioned(self):
        source = SOURCE.read_text(encoding="utf-8")
        self.assertIn("#define PROS_APP_TRUST_KEY_COUNT 1u", source)
        block = source.split("static const uint8_t application_trust_keys", 1)[1]
        block = block.split("};", 1)[0]
        values = bytes(int(value, 16) for value in re.findall(
            r"0x([0-9a-fA-F]{2})u", block
        ))
        self.assertEqual(values, EXPECTED_KEY_ID + EXPECTED_PUBLIC_KEY)
        self.assertEqual(hashlib.sha256(EXPECTED_PUBLIC_KEY).digest()[:16],
                         EXPECTED_KEY_ID)

    def test_no_test_or_init_key_is_in_application_store(self):
        source = SOURCE.read_text(encoding="utf-8")
        block = source.split("static const uint8_t application_trust_keys", 1)[1]
        block = block.split("};", 1)[0]
        self.assertNotIn("PROSENJIT_APP_MANIFEST_TEST_KEYS", block)
        self.assertNotIn("INIT_IMAGE", block)


if __name__ == "__main__":
    unittest.main()
