"""Instruction frequency survey for a PE32 x86 image (recompilation scoping).

Usage: python survey.py <pe> [--top N]
"""
import collections
import os
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
sys.path.insert(0, os.path.join(HERE, "..", "toolchain", "pylib"))
from pe import PE, CfgBuilder  # noqa: E402


def main():
    path = sys.argv[1]
    top = int(sys.argv[sys.argv.index("--top") + 1]) if "--top" in sys.argv else 40
    pe = PE(path)
    cfg = CfgBuilder(pe)
    cfg.sweep()
    counts = collections.Counter()
    prefixes = collections.Counter()
    for rva, (raw, insn) in cfg.insns.items():
        counts[insn.mnemonic] += 1
        if insn.prefix:
            for p in insn.prefix:
                prefixes[insn._cs.reg_name(p.type) if hasattr(p, "type") else str(p)] += 1
    total = sum(counts.values())
    print("%s: %d instructions" % (os.path.basename(path), total))
    for m, c in counts.most_common(top):
        print("  %-10s %7d  %5.2f%%" % (m, c, 100.0 * c / total))
    print("  (distinct mnemonics: %d)" % len(counts))


if __name__ == "__main__":
    main()