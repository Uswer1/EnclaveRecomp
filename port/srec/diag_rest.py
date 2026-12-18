"""Show the exact instruction behind each remaining untranslated reason."""
import collections
import os
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
sys.path.insert(0, os.path.join(HERE, "..", "toolchain", "pylib"))
from pe import PE  # noqa: E402
import srec  # noqa: E402

MODULES = ["Enclave.exe", "MSystem.dll", "MCCDyn.dll", "MXR.dll",
           "Sbz1/GameClasses.dll", "Sbz1/GameWorld.dll", "RndrGL.dll",
           "RndrD3D8.dll", "binkw32.dll"]
GAME = os.path.join(HERE, "..", "..")

examples = collections.defaultdict(list)
counts = collections.Counter()
for rel in MODULES:
    pe = PE(os.path.join(GAME, rel))
    rc = srec.Recompiler(pe, "f_" + os.path.splitext(os.path.basename(rel))[0].lower())
    for s in rc.func_starts:
        for bs in rc.func_blocks.get(s, []):
            b0, b1 = rc.cfg.blocks[bs]
            cur = b0
            while cur < b1:
                rec = rc.cfg.insns.get(cur)
                if rec is None:
                    break
                raw, insn = rec
                try:
                    rc.trans(cur, raw, insn)
                except srec.Unsupported as e:
                    k = str(e)
                    counts[k] += 1
                    if len(examples[k]) < 3:
                        examples[k].append("%X: %s %s" % (
                            cur + pe.image_base, insn.mnemonic, insn.op_str))
                except Exception as e:  # noqa: BLE001
                    k = "EXC %s: %s" % (type(e).__name__, e)
                    counts[k] += 1
                    if len(examples[k]) < 3:
                        examples[k].append("%X: %s %s" % (
                            cur + pe.image_base, insn.mnemonic, insn.op_str))
                cur += len(raw)

total = sum(counts.values())
print("untranslated instructions: %d" % total)
for k, n in counts.most_common(30):
    print("%-30s %6d   %s" % (k, n, " | ".join(examples[k])))