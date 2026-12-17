#!/usr/bin/env python3
"""Create and locally verify a ProsenjitOS v1 Ed25519 /init manifest."""
from __future__ import annotations
import argparse, hashlib, os, struct, subprocess, tempfile
from pathlib import Path

MAGIC=b"PROSINIT"
PREFIX=96
TOTAL=160
MAX_IMAGE=64*1024*1024
DOMAIN=b"ProsenjitOS:init-manifest:v1\0"

def openssl(*args):
    try:
        subprocess.run(["openssl",*args],check=True,stdin=subprocess.DEVNULL,
                       stdout=subprocess.PIPE,stderr=subprocess.PIPE)
    except FileNotFoundError as exc:
        raise ValueError("OpenSSL was not found") from exc
    except subprocess.CalledProcessError as exc:
        detail=exc.stderr.decode("utf-8",errors="replace").strip()
        raise ValueError("OpenSSL failed"+(": "+detail if detail else "")) from exc

def make_prefix(image,key_id,major,minor,sequence):
    if not image or len(image)>MAX_IMAGE: raise ValueError("image must be 1 byte to 64 MiB")
    if len(key_id)!=16 or not any(key_id): raise ValueError("key ID must be 16 nonzero bytes")
    if not 1<=major<=0xffffffff: raise ValueError("ABI major must be nonzero uint32")
    if not 0<=minor<=0xffffffff: raise ValueError("ABI minor must be uint32")
    if not 1<=sequence<=0xffffffffffffffff: raise ValueError("release sequence must be nonzero uint64")
    p=bytearray(PREFIX); p[:8]=MAGIC
    struct.pack_into("<HHIHH",p,8,1,TOTAL,TOTAL,1,0)
    struct.pack_into("<QIIQ",p,20,len(image),major,minor,sequence)
    p[44:60]=key_id; p[60:92]=hashlib.sha256(image).digest()
    return bytes(p)

def main():
    ap=argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--image",required=True)
    ap.add_argument("--private-key",required=True,help="offline owner-controlled Ed25519 PEM key")
    ap.add_argument("--key-id",required=True,help="32 hex characters (16 bytes)")
    ap.add_argument("--release-sequence",required=True,type=int)
    ap.add_argument("--abi-major",type=int,default=1)
    ap.add_argument("--abi-minor",type=int,default=0)
    ap.add_argument("--output",default="init.manifest")
    ap.add_argument("--force",action="store_true")
    a=ap.parse_args()
    try:
        image=Path(a.image).read_bytes(); key=Path(a.private_key)
        if not key.is_file(): raise ValueError("private key file does not exist")
        key_id=bytes.fromhex(a.key_id)
        prefix=make_prefix(image,key_id,a.abi_major,a.abi_minor,a.release_sequence)
        out=Path(a.output); out.parent.mkdir(parents=True,exist_ok=True)
        if out.exists() and not a.force: raise ValueError("output exists; use --force to replace")
        with tempfile.TemporaryDirectory(prefix="pros-init-sign-") as td:
            d=Path(td); msg=d/"message"; sig=d/"signature"; pub=d/"public.pem"; der=d/"public.der"
            msg.write_bytes(DOMAIN+prefix)
            openssl("pkeyutl","-sign","-rawin","-inkey",str(key),"-in",str(msg),"-out",str(sig))
            signature=sig.read_bytes()
            if len(signature)!=64: raise ValueError("key did not produce a 64-byte Ed25519 signature")
            openssl("pkey","-in",str(key),"-pubout","-out",str(pub))
            openssl("pkey","-in",str(key),"-pubout","-outform","DER","-out",str(der))
            public_der=der.read_bytes()
            if len(public_der)<32: raise ValueError("cannot extract Ed25519 public key")
            openssl("pkeyutl","-verify","-rawin","-pubin","-inkey",str(pub),
                    "-in",str(msg),"-sigfile",str(sig))
            manifest=prefix+signature
            if len(manifest)!=TOTAL: raise ValueError("internal manifest length invariant failed")
            tmp=out.with_name(out.name+".tmp")
            try:
                with tmp.open("xb") as f:
                    f.write(manifest); f.flush(); os.fsync(f.fileno())
                if out.exists() and not a.force: raise ValueError("output appeared during signing")
                os.replace(tmp,out)
            finally:
                try: tmp.unlink()
                except FileNotFoundError: pass
        print("Created and locally verified 160-byte init.manifest: "+str(out))
        print("Image SHA-256: "+hashlib.sha256(image).hexdigest())
        print("Key ID: "+key_id.hex())
        print("Ed25519 public key (raw 32-byte hex): "+public_der[-32:].hex())
        print("Keep the private key offline; only public key and key ID may be provisioned.")
    except (OSError,ValueError) as exc:
        ap.error(str(exc))
    return 0

if __name__=="__main__":
    raise SystemExit(main())
