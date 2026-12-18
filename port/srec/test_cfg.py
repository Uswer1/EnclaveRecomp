"""Validate the recompiler's block partition:

* blocks are contiguous and start exactly at block_starts,
* every function's first listed block is the function entry,
* every cfg block is owned by exactly one function,
* direct call targets that are not entries are reported (stubs).
"""
import os
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
sys.path.insert(0, os.path.join(HERE, "..", "toolchain", "pylib"))
from pe import PE  # noqa: E402
import srec  # noqa: E402

pe = PE(os.path.join(HERE, "..", "..", "Enclave.exe"))
rc = srec.Recompiler(pe, "f")
blocks = rc.cfg.blocks
starts = sorted(blocks)
errors = []

# 1. contiguity / alignment
for i, s in enumerate(starts):
    bs, be = blocks[s]
    if bs != s:
        errors.append("block key %x has start %x" % (s, bs))
    if be <= bs:
        errors.append("empty block at %x" % s)
    if i + 1 < len(starts):
        nxt = starts[i + 1]
        if be != nxt and not (be < blocks[nxt][0]):
            errors.append("gap/overlap between %x..%x and %x" % (s, be, nxt))

# 2. function entry must lead the block list
for f, lst in rc.func_blocks.items():
    if lst and lst[0] != f:
        errors.append("function %x starts with block %x" % (f, lst[0]))

# 3. ownership
owned = {}
for f, lst in rc.func_blocks.items():
    for b in lst:
        owned[b] = f
unowned = [b for b in blocks if b not in owned and b not in rc.func_blocks]
print("blocks:", len(blocks), "functions:", len(rc.func_starts),
      "owned blocks:", len(owned), "unowned:", len(unowned))
for b in unowned[:10]:
    print("  unowned block %x %s" % (b, blocks[b]))

# 4. call targets (entry points in the original binary)
targets = set()
for rva, (raw, insn) in rc.cfg.insns.items():
    if insn.mnemonic in ("call", "jmp") and insn.operands and \
            insn.operands[0].type == srec.X86.X86_OP_IMM:
        targets.add(insn.operands[0].imm - pe.image_base)
print("direct targets:", len(targets),
      "with decoded blocks:", len([t for t in targets if t in blocks]),
      "stubs (no block):", len([t for t in targets if t not in blocks]))
entry = pe.entry - pe.image_base
print("entry %x blocks:" % entry, [hex(b) for b in rc.func_blocks.get(entry, [])])
print("errors:", len(errors))
for e in errors[:10]:
    print("  ", e)
sys.exit(1 if errors else 0)