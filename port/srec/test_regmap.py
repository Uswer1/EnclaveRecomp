"""Sanity test for the x86 register mapping used by the recompiler.

Capstone's x86_reg values are not consecutive for 32-bit GPRs; a wrong mapping
silently corrupts the entire translation, so this checks every encoding against
the expected register name.
"""
import os
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, "..", "toolchain", "pylib"))
sys.path.insert(0, HERE)
import capstone  # noqa: E402
import srec  # noqa: E402

md = capstone.Cs(capstone.CS_ARCH_X86, capstone.CS_MODE_32)
md.detail = True
CODES = {
    # push reg / pop reg + mov reg,reg pairs that identify each register
    0: bytes.fromhex("5058"),   # push eax ; pop eax
    1: bytes.fromhex("5159"),   # push ecx ; pop ecx
    2: bytes.fromhex("525a"),   # push edx ; pop edx
    3: bytes.fromhex("535b"),   # push ebx ; pop ebx
    4: bytes.fromhex("545c"),   # push esp ; pop esp
    5: bytes.fromhex("555d"),   # push ebp ; pop ebp
    6: bytes.fromhex("565e"),   # push esi ; pop esi
    7: bytes.fromhex("575f"),   # push edi ; pop edi
}
ok = True
for idx, code in CODES.items():
    insns = list(md.disasm(code, 0x1000))
    if not insns or insns[0].operands[0].type != capstone.x86.X86_OP_REG:
        print("decode failed for reg", idx)
        ok = False
        continue
    reg = insns[0].operands[0].reg
    mapped = srec.GPR32_BY_CS.get(reg)
    name = md.reg_name(reg) if hasattr(md, "reg_name") else None
    good = mapped == idx
    ok = ok and good
    print("%-4s -> %-4s mapped=%s %s" % (srec.REG32[idx], name, mapped,
                                          "OK" if good else "WRONG"))
# 8-bit and 16-bit sets
for name, table, expect in (("lo8", srec.REG8_LOW, 4), ("hi8", srec.REG8_HIGH, 4),
                            ("r16", srec.REG16, 8)):
    print("%-4s entries=%d %s" % (name, len(table), "OK" if len(table) == expect else "WRONG"))
    ok = ok and len(table) == expect
# address operands: [eax+ecx*4+8]
insns = list(md.disasm(bytes.fromhex("8b448808"), 0x1000))
m = insns[0].operands[1].mem
print("mem base=%s index=%s scale=%d disp=%d -> %s" % (
    md.reg_name(m.base), md.reg_name(m.index), m.scale, m.disp,
    "OK" if (srec.GPR32_BY_CS[m.base], srec.GPR32_BY_CS[m.index]) == (0, 1) else "WRONG"))
print("RESULT:", "PASS" if ok else "FAIL")
sys.exit(0 if ok else 1)