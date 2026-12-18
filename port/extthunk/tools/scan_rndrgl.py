#!/usr/bin/env python3
"""Static evidence scan of RndrGL.dll for the extension/proc names it resolves.

Why this exists: the thunk bridge in port/extthunk can only advertise an
extension if the *exact* entry points this plug-in asks for are served.  The
plug-in's table is not documented anywhere, so it is read out of the shipped
binary instead of guessed.

    python port/extthunk/tools/scan_rndrgl.py            # strings + xrefs
    python port/extthunk/tools/scan_rndrgl.py --xref NAME # callers of one name
    python port/extthunk/tools/scan_rndrgl.py --func VA   # disassemble at a VA

Output is data read from the shipped artifact: the extension names, the
`gl*`/`wgl*` symbols in the order the renderer stores them, and the code
references to those strings (so the "does it need every proc non-NULL?"
question can be answered without a debugger).

Requires capstone (port/toolchain/pylib) for --func/--xref.
"""
import argparse
import os
import re
import struct
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
GAME = os.path.abspath(os.path.join(HERE, "..", "..", ".."))
DLL = os.path.join(GAME, "RndrGL.dll")
PYLIB = os.path.join(GAME, "port", "toolchain", "pylib")


class PE:
    def __init__(self, path):
        self.data = open(path, "rb").read()
        d = self.data
        nt = struct.unpack_from("<I", d, 0x3C)[0]
        nsec = struct.unpack_from("<H", d, nt + 6)[0]
        optsz = struct.unpack_from("<H", d, nt + 20)[0]
        opt = nt + 24
        self.image_base = struct.unpack_from("<I", d, opt + 28)[0]
        self.size_image = struct.unpack_from("<I", d, opt + 56)[0]
        so = opt + optsz
        self.sections = []
        for i in range(nsec):
            o = so + i * 40
            name = d[o:o + 8].rstrip(b"\0").decode("latin-1")
            vs, va, rs, rp = struct.unpack_from("<IIII", d, o + 8)
            flags = struct.unpack_from("<I", d, o + 36)[0]
            self.sections.append((name, va, vs, rp, rs, flags))
        self.text = [s for s in self.sections if s[5] & 0x20000000]

    def va_to_off(self, va):
        r = va - self.image_base
        for _, sva, vs, rp, rs, _f in self.sections:
            if sva <= r < sva + max(vs, rs):
                return rp + (r - sva)
        return None

    def off_to_va(self, off):
        for _, sva, vs, rp, rs, _f in self.sections:
            if rp <= off < rp + rs:
                return self.image_base + sva + (off - rp)
        return None

    def strings(self, lo=None, hi=None, minlen=4):
        out = []
        for m in re.finditer(rb"[ -~]{%d,}" % minlen, self.data):
            off = m.start()
            if lo is not None and off < lo:
                continue
            if hi is not None and off > hi:
                continue
            out.append((off, self.off_to_va(off), m.group().decode("ascii")))
        return out


def xrefs_imm(pe, va):
    """Every 32-bit little-endian occurrence of `va` in .text (push/lea/mov)."""
    blob = b"".join(pe.data[s[3]:s[3] + s[4]] for s in pe.text)
    offs = []
    for s in pe.text:
        base = s[3]
        chunk = pe.data[base:base + s[4]]
        for m in re.finditer(re.escape(struct.pack("<I", va)), chunk):
            offs.append(pe.off_to_va(base + m.start()))
    del blob
    return offs


def disasm(pe, va, count=200):
    sys.path.insert(0, PYLIB)
    import capstone                                   # noqa: PLC0415
    md = capstone.Cs(capstone.CS_ARCH_X86, capstone.CS_MODE_32)
    md.detail = False
    off = pe.va_to_off(va)
    if off is None:
        raise SystemExit("VA 0x%X is not mapped" % va)
    code = pe.data[off:off + count * 8]
    out = []
    for insn in md.disasm(code, va):
        out.append("  %08X  %-24s %s %s" % (insn.address,
                                            insn.bytes.hex()[:24],
                                            insn.mnemonic, insn.op_str))
        if len(out) >= count:
            break
    return "\n".join(out)


def find_function_start(pe, va, limit=0x800):
    """Walk back for the 0xCC/int3 padding MSVC puts before a function."""
    off = pe.va_to_off(va)
    for back in range(0, limit):
        o = off - back
        if o <= 0:
            break
        if pe.data[o] == 0xCC and pe.data[o + 1] == 0xCC and pe.data[o + 2] == 0xCC:
            return pe.off_to_va(o + 1)
    return va


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--xref")
    ap.add_argument("--func")
    ap.add_argument("--count", type=int, default=120)
    args = ap.parse_args()

    pe = PE(DLL)

    if args.func:
        va = int(args.func, 0)
        start = find_function_start(pe, va)
        print("; RndrGL.dll image base 0x%X, function start guessed 0x%X"
              % (pe.image_base, start))
        print(disasm(pe, start, args.count))
        return 0

    if args.xref:
        hits = [s for s in pe.strings(minlen=3) if s[2] == args.xref]
        if not hits:
            print("string %r not found" % args.xref)
            return 1
        for off, va, s in hits:
            print("%r at file 0x%X VA 0x%X" % (s, off, va))
            for x in xrefs_imm(pe, va):
                print("   referenced from 0x%X (function ~0x%X)"
                      % (x, find_function_start(pe, x)))
        return 0

    # default: the extension/proc census
    lo = 0x8B400
    hi = 0x91C00
    ext = re.compile(r"^GL_[A-Z0-9_]+$")
    proc = re.compile(r"^(gl|wgl)[A-Za-z0-9]+$")
    print("; extension names and resolved entry points, in binary order")
    for off, va, s in pe.strings(minlen=4):
        if va is None or off < lo or off > hi:
            continue
        kind = "ext " if ext.match(s) else ("proc" if proc.match(s) else "    ")
        print("%08X %s %s" % (va, kind, s))
    return 0


if __name__ == "__main__":
    sys.exit(main())
