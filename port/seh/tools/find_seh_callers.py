#!/usr/bin/env python3
"""Locate *real* call sites of the kernel32 SEH imports and dump their caller.

The linker turns `call [__imp_RtlUnwind]` into `call <jmp-thunk>` where the
thunk is `jmp dword ptr [IAT]`, so a byte search for `FF 15 <iat>` only finds
the thunk.  This script resolves the thunk address first, then searches for
`E8 <rel32>` call sites, and disassembles around them.
"""
import os
import struct
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
SEH = os.path.dirname(HERE)
PORT = os.path.dirname(SEH)
SREC = os.path.join(PORT, "srec")
sys.path.insert(0, SREC)
sys.path.insert(0, os.path.join(PORT, "toolchain", "pylib"))
import capstone  # noqa: E402
from pe import PE  # noqa: E402

GAME = os.path.dirname(PORT)
MODULES = ["Enclave.exe", "MSystem.dll", "MCCDyn.dll", "MXR.dll",
           "Sbz1/GameClasses.dll", "Sbz1/GameWorld.dll", "RndrGL.dll",
           "RndrD3D8.dll"]
WANT = ("RtlUnwind", "RaiseException", "UnhandledExceptionFilter",
        "SetUnhandledExceptionFilter")


def thunks(pe, iat_va):
    """Addresses of `jmp dword ptr [iat_va]` in .text."""
    data = bytes(pe.mem)
    lo, hi = pe.text_range()
    pat = b"\xff\x25" + struct.pack("<I", iat_va)
    out, start = [], lo
    while True:
        k = data.find(pat, start, hi)
        if k < 0:
            return out
        out.append(pe.image_base + k)
        start = k + 1


def callers(pe, target_va):
    data = bytes(pe.mem)
    lo, hi = pe.text_range()
    out, start = [], lo
    while True:
        k = data.find(b"\xe8", start, hi)
        if k < 0:
            return out
        rel = struct.unpack_from("<i", data, k + 1)[0]
        if pe.image_base + k + 5 + rel == target_va:
            out.append(pe.image_base + k)
        start = k + 1


def dump(pe, lo, n):
    md = capstone.Cs(capstone.CS_ARCH_X86, capstone.CS_MODE_32)
    rva = lo - pe.image_base
    for ins in md.disasm(bytes(pe.mem[rva:rva + n]), lo):
        print("   %08x: %-20s %s %s" % (ins.address, ins.bytes.hex(),
                                        ins.mnemonic, ins.op_str))


def main():
    for rel in MODULES:
        path = os.path.join(GAME, rel)
        if not os.path.isfile(path):
            continue
        pe = PE(path)
        print("=" * 76)
        print(rel)
        for imp in pe.imports:
            if imp["name"] not in WANT:
                continue
            iat = pe.image_base + imp["iat_rva"]
            for th in thunks(pe, iat):
                cs = callers(pe, th)
                print("  %s thunk %08x <- %d call site(s)" %
                      (imp["name"], th, len(cs)))
                for c in cs:
                    print("    call at %08x:" % c)
                    dump(pe, max(pe.image_base + pe.text_range()[0], c - 96), 128)


if __name__ == "__main__":
    main()
