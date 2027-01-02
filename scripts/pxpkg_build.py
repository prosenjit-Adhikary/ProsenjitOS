#!/usr/bin/env python3
"""Build signed .pxapp packages with bounded-memory payload processing."""
import argparse,hashlib,io,json,os,struct,subprocess,sys,tarfile,tempfile
from pathlib import Path
USTAR_MAX_FILE_BYTES=(1<<33)-1
IO_CHUNK=1024*1024
def openssl(*args): return subprocess.run(["openssl",*args],check=True,stdout=subprocess.PIPE).stdout
def public_key(key): return openssl("pkey","-in",key,"-pubout","-outform","DER")[-32:]
def sign(key,data):
 with tempfile.TemporaryDirectory() as tmp:
  msg=Path(tmp,"m");msg.write_bytes(data);return openssl("pkeyutl","-sign","-rawin","-inkey",key,"-in",str(msg))
def hash_file(path):
 h=hashlib.sha256();size=0
 with open(path,"rb") as f:
  while True:
   b=f.read(IO_CHUNK)
   if not b:break
   size+=len(b)
   if size>USTAR_MAX_FILE_BYTES:raise ValueError(f"file exceeds .pxapp v1 USTAR member-size field: {path}")
   h.update(b)
 return size,h.hexdigest()
def keygen(a):
 fd=os.open(a.key,os.O_WRONLY|os.O_CREAT|os.O_EXCL,0o600)
 with os.fdopen(fd,"wb") as f:f.write(openssl("genpkey","-algorithm","ed25519"))
 pub=public_key(a.key);print("public key:",pub.hex());print("key id:    ",hashlib.sha256(pub).hexdigest()[:32])
def validate_application_manifest(path,image_path):
 raw=Path(path).read_bytes()
 if len(raw)!=192 or raw[:8]!=b"PROSINIT":raise ValueError("application manifest must be exactly 192-byte execution-manifest v2")
 ver,hdr,total,alg,purpose=struct.unpack_from("<HHIHH",raw,8)
 if (ver,hdr,total,alg,purpose)!=(2,192,192,1,2):raise ValueError("application manifest must use NATIVE_APP execution-manifest v2")
 n,major,minor,seq=struct.unpack_from("<QIIQ",raw,20);size,digest=hash_file(image_path)
 if n!=size or raw[60:92]!=bytes.fromhex(digest):raise ValueError("application manifest does not bind the exact package executable bytes")
 if major!=1 or minor!=0 or seq==0:raise ValueError("application manifest has unsupported ABI or zero release sequence")
 if not any(raw[44:60]) or not any(raw[92:108]) or raw[124:128]!=b"\0"*4:raise ValueError("application manifest has invalid identity or reserved bytes")
 return raw
def build(a):
 entry="payload/bin/"+Path(a.binary).name;payload=[(entry,Path(a.binary),0o755)];seen={entry}
 if a.application_manifest:
  payload.append(("payload/meta/application.manifest",Path(a.application_manifest),0o644));seen.add("payload/meta/application.manifest")
  validate_application_manifest(a.application_manifest,a.binary)
 for item in a.file:
  name,source=item.split("=",1);dest="payload/"+name
  if dest in seen:raise ValueError("duplicate payload path: "+name)
  seen.add(dest);payload.append((dest,Path(source),0o644))
 inventory=[]
 for name,src,mode in sorted(payload):
  size,digest=hash_file(src);inventory.append({"path":name,"sha256":digest,"size":size})
 deps=[]
 for item in a.depends:
  package,_,constraint=item.partition(":");deps.append({"id":package,"version":constraint or "*"})
 mf={"abi":"prosenjitos-native-1","architecture":"x86_64","dependencies":deps,"entry_point":entry,"files":inventory,
 "format":"prosenjitos-pxapp","format_version":1,"id":a.id,"name":a.name,"permissions":a.permission,"publisher":a.publisher,
 "signature_algorithm":"ed25519","signing_key_id":hashlib.sha256(public_key(a.key)).hexdigest()[:32] if a.key else None,"version":a.version}
 raw=(json.dumps(mf,sort_keys=True,separators=(",",":"),ensure_ascii=False)+"\n").encode()
 meta=[("manifest.json",raw,0o644),("META/manifest.sha256",(hashlib.sha256(raw).hexdigest()+"\n").encode(),0o644)]
 if a.key:meta.append(("META/manifest.ed25519",sign(a.key,raw),0o644))
 with tarfile.open(a.output,"w",format=tarfile.USTAR_FORMAT) as tar:
  for name,data,mode in meta:
   ti=tarfile.TarInfo(name);ti.size=len(data);ti.mode=mode;ti.mtime=0;tar.addfile(ti,io.BytesIO(data))
  for name,src,mode in sorted(payload):
   size,_=hash_file(src);ti=tarfile.TarInfo(name);ti.size=size;ti.mode=mode;ti.mtime=0
   with open(src,"rb") as f:tar.addfile(ti,f)
def main():
 p=argparse.ArgumentParser(description=__doc__);sub=p.add_subparsers(dest="command",required=True)
 k=sub.add_parser("keygen");k.add_argument("--key",required=True);k.set_defaults(run=keygen)
 b=sub.add_parser("build")
 for n in ("--id","--name","--publisher","--version","--binary","--output"):b.add_argument(n,required=True)
 b.add_argument("--key");b.add_argument("--application-manifest");b.add_argument("--depends",action="append",default=[])
 b.add_argument("--permission",action="append",default=[]);b.add_argument("--file",action="append",default=[],metavar="PATH=SOURCE");b.set_defaults(run=build)
 a=p.parse_args()
 try:a.run(a)
 except (OSError,ValueError,subprocess.CalledProcessError) as e:sys.exit(f"pxpkg_build: {e}")
if __name__=="__main__":main()
