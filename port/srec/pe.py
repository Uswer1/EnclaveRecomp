"""Static x86 -> aarch64 recompilation prototype for Enclave (2002).

Pipeline
--------
1. Load a PE32 image, map sections at a fixed base, parse imports/exports.
2. Recover a basic-block CFG for the whole .text section using Capstone:
   - roots: entry point, exported names, import thunks, ret-adjacent alignment
     padding, and every direct call/jump target;
   - linear sweep with dead-code discovery, stop at ret/jmp/int3.
3. Emit C source per function: one label per source address, one statement per
   x86 instruction, direct calls bound to native functions (or PE import
   stubs), indirect calls through a generated dispatch function keyed by guest
   address.  A translator thread executes the native function in aarch64 and
   the emulator harness compares architectural state with an independent
   interpreter to provide verification evidence.

Only the subset of x86 needed for the first functions is implemented so far;
unsupported instructions are recorded (not silently dropped) so coverage can be
driven to 100% iteratively.
"""
import argparse
import json
import os
import struct
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, "..", "toolchain", "pylib"))
import capstone  # noqa: E402


class PE:
    def __init__(self, path):
        self.path = path
        with open(path, "rb") as f:
            self.data = f.read()
        d = self.data
        e_lfanew = struct.unpack_from("<I", d, 0x3C)[0]
        assert d[e_lfanew:e_lfanew + 4] == b"PE\0\0"
        coff = e_lfanew + 4
        (self.machine, self.nsections, self.timestamp, _, _, self.size_opt,
         self.characteristics) = struct.unpack_from("<HHIIIHH", d, coff)
        opt = coff + 20
        assert struct.unpack_from("<H", d, opt)[0] == 0x10B, "PE32 only"
        self.entry_rva = struct.unpack_from("<I", d, opt + 16)[0]
        self.image_base = struct.unpack_from("<I", d, opt + 28)[0]
        self.entry = self.image_base + self.entry_rva
        self.size_image = struct.unpack_from("<I", d, opt + 56)[0]
        self.size_headers = struct.unpack_from("<I", d, opt + 60)[0]
        ndirs = struct.unpack_from("<I", d, opt + 92)[0]
        self.dirs = []
        for i in range(min(ndirs, 16)):
            self.dirs.append(struct.unpack_from("<II", d, opt + 96 + i * 8))
        self.sections = []
        sec = opt + self.size_opt
        for i in range(self.nsections):
            b = sec + i * 40
            name = d[b:b + 8].rstrip(b"\0").decode("latin-1")
            vsize, vaddr, rawsize, rawptr = struct.unpack_from("<IIII", d, b + 8)
            chars = struct.unpack_from("<I", d, b + 36)[0]
            self.sections.append(dict(name=name, vaddr=vaddr, vsize=vsize,
                                      rawsize=rawsize, rawptr=rawptr, chars=chars))
        self.mem = bytearray(self.size_image)
        self.mem[:self.size_headers] = d[:self.size_headers]
        for s in self.sections:
            n = min(s["rawsize"], len(self.mem) - s["vaddr"])
            self.mem[s["vaddr"]:s["vaddr"] + n] = d[s["rawptr"]:s["rawptr"] + n]
        self.imports = self._imports()
        self.exports = self._exports()

    def rva2off(self, rva):
        for s in self.sections:
            if s["vaddr"] <= rva < s["vaddr"] + max(s["vsize"], s["rawsize"]):
                return s["rawptr"] + (rva - s["vaddr"])
        return None

    def cstr(self, rva):
        off = self.rva2off(rva)
        if off is None:
            return None
        end = self.data.find(b"\0", off)
        return self.data[off:end].decode("latin-1")

    def _imports(self):
        res = []
        if len(self.dirs) < 2 or not self.dirs[1][0]:
            return res
        off = self.rva2off(self.dirs[1][0])
        i = 0
        while True:
            ilt, _, _, name_rva, iat = struct.unpack_from("<IIIII", self.data, off + i * 20)
            if not (ilt or name_rva or iat):
                break
            dll = self.cstr(name_rva)
            names = []
            t = self.rva2off(ilt or iat)
            k = 0
            while t:
                v = struct.unpack_from("<I", self.data, t + k * 4)[0]
                if v == 0:
                    break
                if v & 0x80000000:
                    names.append((v & 0xFFFF, None))
                else:
                    names.append((None, self.cstr((v & 0x7FFFFFFF) + 2)))
                k += 1
            for idx, (ordv, nm) in enumerate(names):
                res.append(dict(dll=dll, ordinal=ordv, name=nm,
                                iat_rva=iat + idx * 4,
                                ilt_rva=(ilt + idx * 4) if ilt else None))
            i += 1
        return res

    def _exports(self):
        res = []
        if len(self.dirs) < 1 or not self.dirs[0][0]:
            return res
        off = self.rva2off(self.dirs[0][0])
        (_, _, _, _, name_rva, base, nfuncs, nnames, addr_funcs,
         addr_names, addr_ords) = struct.unpack_from("<IIHHIIIIIII", self.data, off)
        dllname = self.cstr(name_rva)
        noff, ooff, foff = (self.rva2off(addr_names), self.rva2off(addr_ords),
                            self.rva2off(addr_funcs))
        if noff is None:
            return res
        for i in range(nnames):
            nrva = struct.unpack_from("<I", self.data, noff + i * 4)[0]
            ordv = struct.unpack_from("<H", self.data, ooff + i * 2)[0]
            frva = struct.unpack_from("<I", self.data, foff + ordv * 4)[0]
            res.append(dict(dll=dllname, name=self.cstr(nrva), ordinal=ordv + base,
                            rva=frva))
        return res

    def text_range(self):
        for s in self.sections:
            if s["name"] == ".text":
                return s["vaddr"], s["vaddr"] + s["vsize"]
        raise SystemExit("no .text")


class CfgBuilder:
    """Recover basic blocks for one PE image."""

    def __init__(self, pe):
        self.pe = pe
        self.md = capstone.Cs(capstone.CS_ARCH_X86, capstone.CS_MODE_32)
        self.md.detail = True
        self.text_lo, self.text_hi = pe.text_range()
        self.insns = {}        # rva -> (bytes, cs instruction)
        self.block_starts = set()
        self.targets = set()

    def decode(self, rva):
        """Decode one instruction inside .text (cached)."""
        if rva in self.insns:
            return self.insns[rva]
        # the guest also executes code outside .text (the BINK blob is one)
        lo, hi = self.text_lo, self.text_hi
        for sec in self.pe.sections:
            if sec["rawsize"]:
                lo = min(lo, sec["vaddr"])
                hi = max(hi, sec["vaddr"] + sec["rawsize"])
        if not (lo <= rva < hi):
            return None
        off = rva
        code = bytes(self.pe.mem[off:min(off + 16, hi)])
        for insn in self.md.disasm(code, self.pe.image_base + rva, count=1):
            rec = (bytes(insn.bytes), insn)
            self.insns[rva] = rec
            return rec
        return None

    def exec_sections(self):
        """(lo, hi) of every section flagged executable, in address order."""
        out = []
        for sec in self.pe.sections:
            if sec["rawsize"] and (sec["chars"] & 0x20000000):
                out.append((sec["vaddr"], sec["vaddr"] + sec["rawsize"]))
        return sorted(out)

    def sweep(self):
        pe = self.pe
        roots = {pe.entry - pe.image_base}
        for e in pe.exports:
            if e["rva"]:
                roots.add(e["rva"])
        for imp in pe.imports:
            if imp["ilt_rva"] is None and imp["iat_rva"]:
                roots.add(imp["iat_rva"])
        lo, hi = self.text_lo, self.text_hi
        blocks = {}
        ranges = self.exec_sections() or [(lo, hi)]
        for (rlo, rhi) in ranges:
            self._sweep_range(rlo, rhi, blocks)
        self.blocks = blocks
        return blocks

    def _sweep_range(self, lo, hi, blocks):
        rva = lo
        while rva < hi:
            if rva in self.block_starts or self.is_padding(rva):
                rva += 1
                continue
            self.block_starts.add(rva)
            start = rva
            cur = rva
            ninstr = 0
            while cur < hi:
                d = self.decode(cur)
                if d is None:
                    break
                raw, insn = d
                nxt = cur + len(raw)
                mnem = insn.mnemonic
                if mnem in ("ret", "retf") or (mnem == "int3" and cur != start):
                    cur = nxt
                    break
                if mnem == "jmp":
                    cur = nxt
                    break
                cur = nxt
                ninstr += 1
                # a real block ends at a branch: a long unbranched run is data
                if ninstr >= 8192:
                    break
            if ninstr >= 8192:
                # do not create a block from a data run; skip the area
                self.block_starts.discard(start)
                rva = cur
                continue
            blocks[start] = (start, cur)
            rva = cur

    def decode_block(self, rva, limit=None, max_instr=512):
        """Decode one basic block starting at `rva`.

        Stops after a terminator (ret/jmp/int3) or when the next address is a
        known block start.  Returns the end address, or None when nothing
        decodable was found.  Used for entries the linear sweep never reached.
        """
        # code may live outside .text (the BINK blob is one); allow every section
        lo, hi = self.text_lo, self.text_hi
        for sec in self.pe.sections:
            if sec["rawsize"]:
                lo = min(lo, sec["vaddr"])
                hi = max(hi, sec["vaddr"] + sec["rawsize"])
        if not (lo <= rva < hi):
            return None
        if not self.in_section(rva):
            return None
        cur = rva
        sec_end = self.section_end_of(rva)
        end_limit = min(hi, sec_end) if limit is None else min(hi, sec_end, limit)
        ninstr = 0
        while cur < end_limit:
            ninstr += 1
            if ninstr > max_instr:
                # a real block ends at a branch; a long run is data, not code
                return None
            if cur != rva and cur in self.block_starts:
                break
            d = self.decode(cur)
            if d is None:
                break
            raw, insn = d
            mnem = insn.mnemonic
            cur += len(raw)
            if mnem in ("ret", "retf", "jmp", "int3", "ud2", "hlt"):
                break
        if cur == rva:
            return None
        return cur

    def in_section(self, rva):
        """True when `rva` lies inside a section that has file bytes."""
        for sec in self.pe.sections:
            if sec["rawsize"] and sec["vaddr"] <= rva < sec["vaddr"] + sec["rawsize"]:
                return True
        return False

    def section_end_of(self, rva):
        """End of the section that contains `rva` (or the image end)."""
        best = None
        for sec in self.pe.sections:
            if not sec["rawsize"]:
                continue
            lo = sec["vaddr"]
            hi = sec["vaddr"] + sec["rawsize"]
            if lo <= rva < hi:
                return hi
            if hi > rva and (best is None or hi < best):
                best = hi
        return best if best is not None else rva

    def is_padding(self, rva):
        m = self.pe.mem
        b = m[rva]
        if b in (0xCC, 0x90):
            return True
        # 00 00 add [eax],al chains (common MSVC padding)
        return b == 0 and m[rva + 1] == 0 and m[rva + 2] == 0


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("pe")
    ap.add_argument("--out", default=None)
    a = ap.parse_args()
    pe = PE(a.pe)
    cfg = CfgBuilder(pe)
    blocks = cfg.sweep()
    insn_count = sum(1 for _ in cfg.insns)
    print("%s base=0x%x entry=0x%x sections=%d imports=%d exports=%d" % (
        os.path.basename(a.pe), pe.image_base, pe.entry, len(pe.sections),
        len(pe.imports), len(pe.exports)))
    print("blocks=%d insns=%d text=0x%x..0x%x" % (len(blocks), insn_count,
                                                 cfg.text_lo, cfg.text_hi))
    if a.out:
        with open(a.out, "w") as f:
            json.dump({"image_base": pe.image_base, "entry": pe.entry,
                       "blocks": [[s, e] for s, e in sorted(blocks.items())]}, f)
        print("wrote", a.out)


if __name__ == "__main__":
    main()