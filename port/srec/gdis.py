"""Disassemble a guest address range from a PE for spot checks."""
import sys
import os

HERE = os.path.dirname(os.path.abspath(__file__))
SREC = os.path.dirname(HERE)
sys.path.insert(0, SREC)
sys.path.insert(0, os.path.join(SREC, "..", "toolchain", "pylib"))
import capstone  # noqa: E402
from pe import PE  # noqa: E402


def main():
    pe_path = sys.argv[1]
    start = int(sys.argv[2], 16)
    stop = int(sys.argv[3], 16)
    pe = PE(pe_path)
    md = capstone.Cs(capstone.CS_ARCH_X86, capstone.CS_MODE_32)
    md.detail = True
    rva = start - pe.image_base
    code = bytes(pe.mem[rva:rva + (stop - start)])
    for insn in md.disasm(code, start):
        print("%08X: %-28s %s %s" % (insn.address, insn.bytes.hex(), insn.mnemonic,
                                     insn.op_str))


if __name__ == "__main__":
    main()