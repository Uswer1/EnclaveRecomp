"""Diagnose why x87 instructions are reported as untranslated."""
import os
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
sys.path.insert(0, os.path.join(HERE, "..", "toolchain", "pylib"))
from pe import PE  # noqa: E402
import srec  # noqa: E402

pe = PE(os.path.join(HERE, "..", "..", "Enclave.exe"))
rc = srec.Recompiler(pe, "f")
TARGETS = {"fld", "fstp", "fmul", "fadd", "fsub", "fnstsw", "faddp", "fcomp",
           "fxch", "fild", "fst", "fili", "fsubp", "fchs", "fabs", "fdiv",
           "fsubr", "fsqrt", "fcompp", "fistp", "fldz", "fld1", "fdivr",
           "fcom", "fdivp", "fsin", "fcos", "fldcw", "fpatan", "fyl2x"}
seen = {}
for rva, (raw, insn) in rc.cfg.insns.items():
    m = insn.mnemonic
    if m in TARGETS and m not in seen:
        try:
            rc.trans(rva, raw, insn)
            seen[m] = ("OK", insn.op_str)
        except srec.Unsupported as e:
            seen[m] = ("UNSUP: %s" % e, insn.op_str)
        except Exception as e:  # noqa: BLE001
            seen[m] = ("ERR %s: %s" % (type(e).__name__, e), insn.op_str)
print("x87 sample results:")
for m in sorted(seen):
    status, ops = seen[m]
    print("  %-8s %-46s %s" % (m, ops[:46], status))