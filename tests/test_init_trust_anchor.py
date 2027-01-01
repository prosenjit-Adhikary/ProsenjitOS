#!/usr/bin/env python3
"""Verify the PEM, compiled Ed25519 key, and immutable key ID are identical."""
from __future__ import annotations

import base64
import hashlib
import re
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
PEM_PATH = ROOT / "prosenjitos-init-public.pem"
SOURCE_PATH = ROOT / "kernel" / "init_trust_store.c"
SPKI_PREFIX = bytes.fromhex("302a300506032b6570032100")


def fail(message: str) -> None:
    raise SystemExit(f"init trust-anchor consistency: {message}")


pem_lines = PEM_PATH.read_text(encoding="ascii").splitlines()
if len(pem_lines) != 3 or pem_lines[0] != "-----BEGIN PUBLIC KEY-----" or pem_lines[2] != "-----END PUBLIC KEY-----":
    fail("PEM must contain exactly one PUBLIC KEY block")
try:
    der = base64.b64decode(pem_lines[1], validate=True)
except Exception as exc:
    fail(f"invalid PEM Base64: {exc}")
if base64.b64encode(der).decode("ascii") != pem_lines[1]:
    fail("PEM Base64 is not canonical")
if len(der) != len(SPKI_PREFIX) + 32 or not der.startswith(SPKI_PREFIX):
    fail("PEM is not an Ed25519 SubjectPublicKeyInfo with a 32-byte key")
pem_key = der[len(SPKI_PREFIX):]

source = SOURCE_PATH.read_text(encoding="utf-8")
match = re.search(
    r"kernel_trust_keys\[\]\s*=\s*\{\s*\{\s*\{\s*([^}]*)\}\s*,\s*\{([^}]*)\}\s*,\s*PROS_INIT_KEY_PURPOSE_INIT_IMAGE\s*,\s*1u\s*,\s*0u\s*\}\s*,",
    source,
    re.DOTALL,
)
if not match:
    fail("could not locate the first immutable kernel trust entry")


def c_bytes(fragment: str) -> bytes:
    values = re.findall(r"0x([0-9a-fA-F]{2})u", fragment)
    residue = re.sub(r"0x[0-9a-fA-F]{2}u|[\s,]", "", fragment)
    if residue:
        fail(f"unexpected C initializer syntax: {residue!r}")
    return bytes(int(value, 16) for value in values)


compiled_key_id = c_bytes(match.group(1))
compiled_key = c_bytes(match.group(2))
if len(compiled_key_id) != 16 or len(compiled_key) != 32:
    fail("compiled key entry has incorrect byte lengths")
if compiled_key != pem_key:
    fail("PEM public key does not match the compiled kernel trust anchor")
expected_key_id = hashlib.sha256(pem_key).digest()[:16]
if compiled_key_id != expected_key_id:
    fail("compiled key ID is not the first 16 bytes of SHA-256(raw public key)")

print("Init trust-anchor consistency passed (PEM, compiled key, and SHA-256 key ID match).")
