#!/usr/bin/env python3
"""gl_usage.py -- how often RndrGL.dll reaches each opengl32 entry point.

Motivation: the compatibility layer has to be prioritised, and the only honest
priority signal is what the shipped binary actually calls.  This walks the
import directory of RndrGL.dll (and any other image given on the command line),
resolves each imported GL entry point's IAT slot, and counts the call/jump
sites that reference it inside .text.

Note on the address arithmetic: RndrGL.dll is a DLL linked at 0x10000000, so the
encoded operand of `call dword ptr [__imp_glFoo]` is image_base + iat_rva, not
the bare RVA.  Miss that and every count comes out as zero.

Usage:
    python port/gles/tools/gl_usage.py               # defaults to RndrGL.dll
    python port/gles/tools/gl_usage.py --module d3d8 RndrD3D8.dll
    python port/gles/tools/gl_usage.py --json
"""
import argparse
import json
import os
import struct
import sys
from collections import OrderedDict

HERE = os.path.dirname(os.path.abspath(__file__))
GLES = os.path.dirname(HERE)                  # port/gles
PORT = os.path.dirname(GLES)                  # port
ROOT = os.path.dirname(PORT)                  # <repo root>
sys.path.insert(0, os.path.join(PORT, "srec"))
sys.path.insert(0, os.path.join(PORT, "toolchain", "pylib"))

import pe  # noqa: E402  (port/srec/pe.py -- the workspace's PE reader)


def count_calls(image, module_prefix):
    p = pe.PE(image)
    im = p._imports()
    lo, hi = p.text_range()
    off = p.rva2off(lo)
    text = p.data[off:off + (hi - lo)]
    base = p.image_base
    out = OrderedDict()
    for e in im:
        dll = e["dll"].lower()
        if not dll.startswith(module_prefix):
            continue
        if not e["name"]:
            continue
        target = base + e["iat_rva"]
        hits = 0
        for op in (0x15, 0x25):          # call [mem], jmp [mem]
            pat = bytes([0xFF, op]) + struct.pack("<I", target)
            i = 0
            while True:
                i = text.find(pat, i)
                if i < 0:
                    break
                hits += 1
                i += 1
        out[e["name"]] = out.get(e["name"], 0) + hits
    return out, len(text)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("image", nargs="?", default=os.path.join(ROOT, "RndrGL.dll"))
    ap.add_argument("--module", default="opengl32")
    ap.add_argument("--json", action="store_true")
    args = ap.parse_args()

    usage, text_len = count_calls(args.image, args.module.lower())
    total = sum(usage.values())
    zero = [k for k, v in usage.items() if v == 0]
    if args.json:
        print(json.dumps({"image": args.image, "module": args.module,
                          "text_bytes": text_len, "call_sites": usage,
                          "total": total, "unused": zero}, indent=1))
        return 0
    print("%s: %d %s entry points, %d call/jump sites in %d bytes of .text"
          % (os.path.basename(args.image), len(usage), args.module, total,
             text_len))
    for name, n in sorted(usage.items(), key=lambda kv: -kv[1]):
        print("  %-28s %3d" % (name, n))
    if zero:
        print("  never called: %s" % ", ".join(zero))
    return 0


if __name__ == "__main__":
    sys.exit(main())
