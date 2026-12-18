"""Continue build_apk.py after the native library was built without ninja."""
import os
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
PORT = os.path.join(ROOT, "port")
sys.path.insert(0, os.path.join(PORT, "apk", "tools"))
import build_apk as b

so = os.path.join(b.BUILD, "native", "libenclave_port.so")
if not os.path.exists(so):
    raise SystemExit("missing %s" % so)

tools = b.Tools()
print("using native library", so, os.path.getsize(so), "bytes", flush=True)
classes = b.stage_java(tools)
dex = b.stage_dex(tools, classes)
unsigned = b.stage_package(tools, dex, so)
aligned = b.stage_align(tools, unsigned)
keystore = b.stage_keystore(tools)
apk = b.stage_sign(tools, aligned, keystore)
ok = b.stage_verify(tools, apk)
print("PACKAGE RESULT:", "PASSED" if ok else "FAILED", flush=True)
sys.exit(0 if ok else 1)
