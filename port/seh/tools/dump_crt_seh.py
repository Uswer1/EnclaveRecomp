#!/usr/bin/env python3
"""Disassemble the SEH-relevant CRT functions recovered from the shipped images.

  python tools/dump_crt_seh.py                     # Enclave.exe defaults
  python tools/dump_crt_seh.py <module> <hexaddr> <hexlen>

Evidence for README.md: it shows, in the *original* MSVC-compiled code,

  * how `_CxxThrowException` builds the RaiseException(0xE06D7363) arguments,
  * how `_global_unwind2` calls RtlUnwind (argument order + target ip),
  * what an MSVC SEH3 frame prologue writes into `fs:[0]`,
  * what the per-function `__ehhandler$...` thunks jump to.
"""
import os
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


def dump(pe, lo, n):
    md = capstone.Cs(capstone.CS_ARCH_X86, capstone.CS_MODE_32)
    md.detail = True
    rva = lo - pe.image_base
    code = bytes(pe.mem[rva:rva + n])
    for ins in md.disasm(code, lo):
        print("%08x: %-26s %s %s" % (ins.address, ins.bytes.hex(),
                                     ins.mnemonic, ins.op_str))


def main():
    rel = sys.argv[1] if len(sys.argv) > 1 else "Enclave.exe"
    lo = int(sys.argv[2], 16) if len(sys.argv) > 2 else 0x0046fde0
    n = int(sys.argv[3], 16) if len(sys.argv) > 3 else 0x180
    pe = PE(os.path.join(GAME, rel))
    print("%s base=%08x  %08x..%08x" % (rel, pe.image_base, lo, lo + n))
    dump(pe, lo, n)


if __name__ == "__main__":
    main()
