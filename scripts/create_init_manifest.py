#!/usr/bin/env python3
"""Create and locally verify a ProsenjitOS v2 Ed25519 execution manifest."""
from __future__ import annotations

import argparse
import hashlib
import os
import struct
import subprocess
import tempfile
from pathlib import Path

MAGIC = b"PROSINIT"
PREFIX_BYTES = 128
MANIFEST_BYTES = 192
ARTIFACT_ID_BYTES = 16
CAPABILITY_RIGHTS_ALL = 0x3F
SYSCALL_POLICY_ALL = 0xFF
MAX_IMAGE_BYTES = 64 * 1024 * 1024
PURPOSES = {
    "INIT_IMAGE": 1,
    "NATIVE_APP": 2,
    "DRIVER": 3,
    "PACKAGE": 4,
}
DOMAIN_PREFIX = b"ProsenjitOS:execution-manifest:v2:"
ED25519_SPKI_PREFIX = bytes.fromhex("302a300506032b6570032100")


def openssl(*args: str) -> None:
    try:
        subprocess.run(
            ["openssl", *args],
            check=True,
            stdin=subprocess.DEVNULL,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
        )
    except FileNotFoundError as exc:
        raise ValueError("OpenSSL was not found") from exc
    except subprocess.CalledProcessError as exc:
        detail = exc.stderr.decode("utf-8", errors="replace").strip()
        raise ValueError("OpenSSL failed" + (": " + detail if detail else "")) from exc


def make_prefix(image: bytes, key_id: bytes, artifact_id: bytes,
                held_capabilities: int, delegable_capabilities: int,
                syscalls: int, major: int, minor: int,
                sequence: int, purpose: int) -> bytes:
    if not image or len(image) > MAX_IMAGE_BYTES:
        raise ValueError("image must be 1 byte to 64 MiB")
    if len(key_id) != 16 or not any(key_id):
        raise ValueError("key ID must be 16 nonzero bytes")
    if len(artifact_id) != ARTIFACT_ID_BYTES or not any(artifact_id):
        raise ValueError("artifact ID must be 16 nonzero bytes")
    if not 0 <= held_capabilities <= CAPABILITY_RIGHTS_ALL:
        raise ValueError("held capability request contains unknown bits")
    if not 0 <= delegable_capabilities <= CAPABILITY_RIGHTS_ALL:
        raise ValueError("delegable capability request contains unknown bits")
    if not 0 <= syscalls <= SYSCALL_POLICY_ALL:
        raise ValueError("syscall request contains unknown bits")
    if major != 1 or minor != 0:
        raise ValueError("unsupported init ABI; this kernel supports ABI 1.0 only")
    if not 1 <= sequence <= 0xFFFFFFFFFFFFFFFF:
        raise ValueError("release sequence must be nonzero uint64")
    if purpose not in PURPOSES.values():
        raise ValueError("unsupported execution purpose")

    prefix = bytearray(PREFIX_BYTES)
    prefix[:8] = MAGIC
    struct.pack_into("<HHIHH", prefix, 8, 2, MANIFEST_BYTES,
                     MANIFEST_BYTES, 1, purpose)
    struct.pack_into("<QIIQ", prefix, 20, len(image), major, minor, sequence)
    prefix[44:60] = key_id
    prefix[60:92] = hashlib.sha256(image).digest()
    prefix[92:108] = artifact_id
    struct.pack_into("<III", prefix, 108, held_capabilities,
                     delegable_capabilities, syscalls)
    # Bytes 120..127 are reserved and remain zero.
    return bytes(prefix)


def publish_manifest(output: Path, manifest: bytes, force: bool) -> None:
    """Publish atomically without clobbering another writer's output."""
    fd, temporary_name = tempfile.mkstemp(
        prefix=output.name + ".", suffix=".tmp", dir=str(output.parent)
    )
    temporary = Path(temporary_name)
    try:
        with os.fdopen(fd, "wb") as stream:
            stream.write(manifest)
            stream.flush()
            os.fsync(stream.fileno())

        if force:
            os.replace(temporary, output)
        else:
            # A same-filesystem hard link is an atomic no-replace publish:
            # it fails with EEXIST if another process created output meanwhile.
            os.link(temporary, output)
            temporary.unlink()

        directory_fd = os.open(
            str(output.parent),
            os.O_RDONLY | getattr(os, "O_DIRECTORY", 0),
        )
        try:
            os.fsync(directory_fd)
        finally:
            os.close(directory_fd)
    finally:
        # This path is unique to this invocation; never remove a caller-owned
        # fixed-name .tmp file when exclusive creation or publication fails.
        try:
            temporary.unlink()
        except FileNotFoundError:
            pass


def create(args: argparse.Namespace) -> None:
    image = Path(args.image).read_bytes()
    key = Path(args.private_key)
    if not key.is_file():
        raise ValueError("private key file does not exist")
    key_id = bytes.fromhex(args.key_id)
    purpose = PURPOSES[args.purpose]
    artifact_id = bytes.fromhex(args.artifact_id)
    prefix = make_prefix(
        image, key_id, artifact_id, args.held_capabilities,
        args.delegable_capabilities, args.syscalls, args.abi_major,
        args.abi_minor, args.release_sequence, purpose
    )
    domain = DOMAIN_PREFIX + args.purpose.encode("ascii") + b"\0"

    output = Path(args.output)
    output.parent.mkdir(parents=True, exist_ok=True)
    if output.exists() and not args.force:
        raise ValueError("output exists; use --force to replace")

    with tempfile.TemporaryDirectory(prefix="pros-init-sign-") as directory:
        work = Path(directory)
        message_file = work / "message"
        signature_file = work / "signature"
        public_pem_file = work / "public.pem"
        public_der_file = work / "public.der"
        message_file.write_bytes(domain + prefix)

        openssl("pkeyutl", "-sign", "-rawin", "-inkey", str(key),
                "-in", str(message_file), "-out", str(signature_file))
        signature = signature_file.read_bytes()
        if len(signature) != 64:
            raise ValueError("key did not produce a 64-byte Ed25519 signature")

        openssl("pkey", "-in", str(key), "-pubout", "-out", str(public_pem_file))
        openssl("pkey", "-in", str(key), "-pubout", "-outform", "DER",
                "-out", str(public_der_file))
        public_der = public_der_file.read_bytes()
        if len(public_der) != len(ED25519_SPKI_PREFIX) + 32 or not public_der.startswith(ED25519_SPKI_PREFIX):
            raise ValueError("private key is not an Ed25519 key")
        public_raw = public_der[len(ED25519_SPKI_PREFIX):]
        expected_key_id = hashlib.sha256(public_raw).digest()[:16]
        if key_id != expected_key_id:
            raise ValueError(
                "key ID must equal the first 16 bytes of SHA-256(public key): "
                + expected_key_id.hex()
            )

        openssl("pkeyutl", "-verify", "-rawin", "-pubin", "-inkey",
                str(public_pem_file), "-in", str(message_file),
                "-sigfile", str(signature_file))

        manifest = prefix + signature
        if len(manifest) != MANIFEST_BYTES:
            raise ValueError("internal manifest length invariant failed")
        publish_manifest(output, manifest, args.force)

    print("Created and locally verified 192-byte v2 execution manifest: " + str(output))
    print("Artifact ID: " + artifact_id.hex())
    print("Held capabilities: 0x%08x" % args.held_capabilities)
    print("Delegable capabilities: 0x%08x" % args.delegable_capabilities)
    print("Requested syscalls: 0x%08x" % args.syscalls)
    print("Image SHA-256: " + hashlib.sha256(image).hexdigest())
    print("Key ID: " + key_id.hex())
    print("Ed25519 public key (raw 32-byte hex): " + public_raw.hex())
    print("Keep the private key offline; only public key and key ID may be provisioned.")


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--image", required=True)
    parser.add_argument("--private-key", required=True,
                        help="offline owner-controlled Ed25519 PEM key")
    parser.add_argument("--key-id", required=True,
                        help="32 hex characters (16 bytes)")
    parser.add_argument("--artifact-id", required=True,
                        help="32 hex characters (immutable 16-byte artifact identity)")
    parser.add_argument("--held-capabilities", type=lambda value: int(value, 0),
                        default=0, help="requested held capability mask (default: none)")
    parser.add_argument("--delegable-capabilities", type=lambda value: int(value, 0),
                        default=0, help="requested delegable capability mask (default: none)")
    parser.add_argument("--syscalls", type=lambda value: int(value, 0),
                        default=0, help="requested syscall mask (default: none)")
    parser.add_argument("--release-sequence", required=True, type=int)
    parser.add_argument("--purpose", choices=tuple(PURPOSES), default="INIT_IMAGE")
    parser.add_argument("--abi-major", type=int, default=1)
    parser.add_argument("--abi-minor", type=int, default=0)
    parser.add_argument("--output", default="init.manifest")
    parser.add_argument("--force", action="store_true")
    args = parser.parse_args()
    try:
        create(args)
    except (OSError, ValueError) as exc:
        parser.error(str(exc))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
