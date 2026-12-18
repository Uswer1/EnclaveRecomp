"""List every distinct mnemonic in all game modules with counts.

Used to scope translation work: implement exactly what ships.
"""
import collections
import json
import os
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
sys.path.insert(0, os.path.join(HERE, "..", "toolchain", "pylib"))
from pe import PE, CfgBuilder  # noqa: E402

GAME = os.path.join(HERE, "..", "..")
MODULES = ["Enclave.exe", "MSystem.dll", "MCCDyn.dll", "MXR.dll",
           "Sbz1/GameClasses.dll", "Sbz1/GameWorld.dll", "RndrGL.dll",
           "RndrD3D8.dll", "binkw32.dll"]


def main():
    total = collections.Counter()
    operand_shapes = collections.defaultdict(collections.Counter)
    for rel in MODULES:
        pe = PE(os.path.join(GAME, rel))
        cfg = CfgBuilder(pe)
        cfg.sweep()
        for rva, (raw, insn) in cfg.insns.items():
            total[insn.mnemonic] += 1
            # coarse operand shape: reg / mem / imm per operand
            shape = []
            for o in insn.operands:
                shape.append({1: "r", 2: "i", 3: "m"}.get(o.type, "?"))
            operand_shapes[insn.mnemonic]["".join(shape)] += 1
    with open(os.path.join(HERE, "mnemonics.json"), "w") as f:
        json.dump({"counts": dict(total),
                   "shapes": {k: dict(v) for k, v in operand_shapes.items()}}, f, indent=1)
    print("distinct mnemonics:", len(total))
    for m, c in total.most_common(120):
        shapes = ", ".join("%s:%d" % (s, n) for s, n in
                           operand_shapes[m].most_common(3))
        print("%-14s %7d   %s" % (m, c, shapes))


if __name__ == "__main__":
    main()