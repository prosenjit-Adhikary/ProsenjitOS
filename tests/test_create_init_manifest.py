#!/usr/bin/env python3
"""Host tests for the offline init manifest signing utility."""
from pathlib import Path
import hashlib, shutil, struct, subprocess, sys, tempfile, unittest
SCRIPT=Path(__file__).resolve().parents[1]/"scripts"/"create_init_manifest.py"

@unittest.skipUnless(shutil.which("openssl"),"OpenSSL required")
class ManifestToolTests(unittest.TestCase):
    def test_sign_and_verify(self):
        with tempfile.TemporaryDirectory() as td:
            d=Path(td); image=d/"init.elf"; key=d/"owner.pem"; out=d/"init.manifest"
            payload=b"minimal ELF fixture bytes for offline signing test"; image.write_bytes(payload)
            subprocess.run(["openssl","genpkey","-algorithm","ED25519","-out",str(key)],check=True,capture_output=True)
            result=subprocess.run([sys.executable,str(SCRIPT),"--image",str(image),
                "--private-key",str(key),"--key-id","00112233445566778899aabbccddeeff",
                "--release-sequence","7","--output",str(out)],check=True,text=True,capture_output=True)
            m=out.read_bytes()
            self.assertEqual(len(m),160); self.assertEqual(m[:8],b"PROSINIT")
            self.assertEqual(struct.unpack_from("<HHIHH",m,8),(1,160,160,1,0))
            self.assertEqual(struct.unpack_from("<QIIQ",m,20),(len(payload),1,0,7))
            self.assertEqual(m[44:60],bytes.fromhex("00112233445566778899aabbccddeeff"))
            self.assertEqual(m[60:92],hashlib.sha256(payload).digest())
            self.assertEqual(m[92:96],b"\0"*4); self.assertEqual(len(m[96:]),64)
            self.assertIn("locally verified",result.stdout)
            msg=d/"message"; sig=d/"sig"; pub=d/"pub.pem"
            msg.write_bytes(b"ProsenjitOS:init-manifest:v1\0"+m[:96]); sig.write_bytes(m[96:])
            subprocess.run(["openssl","pkey","-in",str(key),"-pubout","-out",str(pub)],check=True,capture_output=True)
            subprocess.run(["openssl","pkeyutl","-verify","-rawin","-pubin","-inkey",str(pub),
                            "-in",str(msg),"-sigfile",str(sig)],check=True,capture_output=True)

    def test_rejects_zero_key_id(self):
        with tempfile.TemporaryDirectory() as td:
            d=Path(td); image=d/"init"; key=d/"key.pem"; out=d/"out"
            image.write_bytes(b"image")
            subprocess.run(["openssl","genpkey","-algorithm","ED25519","-out",str(key)],check=True,capture_output=True)
            r=subprocess.run([sys.executable,str(SCRIPT),"--image",str(image),"--private-key",str(key),
                "--key-id","00"*16,"--release-sequence","1","--output",str(out)],capture_output=True)
            self.assertNotEqual(r.returncode,0); self.assertFalse(out.exists())

if __name__=="__main__": unittest.main()
