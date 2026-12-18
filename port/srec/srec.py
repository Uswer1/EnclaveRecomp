"""Enclave static recompiler: x86 (i386) PE32 -> C -> native AArch64.

The generated C addresses guest memory through a 32-bit flat image and keeps
guest registers in a `cpu_t`.  `g_cpu` is a global so that the emitted code
(which mirrors i386 register pressure: pushes, x87 stack swaps, flag reuse)
stays as close to the original instruction sequence as possible.
"""
import bisect
import os
import struct
import io
import re
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
sys.path.insert(0, os.path.join(HERE, "..", "toolchain", "pylib"))
import capstone  # noqa: E402
from capstone import x86 as cs_x86  # noqa: E402

from pe import PE, CfgBuilder  # noqa: E402
import fpu_translate  # noqa: E402
import translate_extra  # noqa: E402

from x86_common import REG32, Unsupported, g  # noqa: E402

X86 = cs_x86
# Capstone's register-enum layout for 32-bit GPRs is NOT eax..edi in order:
# eax, ecx, edx, ebx, esp, ebp, esi, edi -> 35, 36, 37, 38, 48(esp)... so the
# mapping must be explicit.
GPR32_BY_CS = {
    X86.X86_REG_EAX: 0, X86.X86_REG_ECX: 1, X86.X86_REG_EDX: 2,
    X86.X86_REG_EBX: 3, X86.X86_REG_ESP: 4, X86.X86_REG_EBP: 5,
    X86.X86_REG_ESI: 6, X86.X86_REG_EDI: 7,
}
# 8-bit low registers
REG8_LOW = {X86.X86_REG_AL: 0, X86.X86_REG_CL: 1, X86.X86_REG_DL: 2, X86.X86_REG_BL: 3}
REG8_HIGH = {X86.X86_REG_AH: 0, X86.X86_REG_CH: 1, X86.X86_REG_DH: 2, X86.X86_REG_BH: 3}
REG16 = {X86.X86_REG_AX: 0, X86.X86_REG_CX: 1, X86.X86_REG_DX: 2, X86.X86_REG_BX: 3,
         X86.X86_REG_SP: 4, X86.X86_REG_BP: 5, X86.X86_REG_SI: 6, X86.X86_REG_DI: 7}
SEG_REGS = {X86.X86_REG_GS: "gs", X86.X86_REG_FS: "fs", X86.X86_REG_CS: "cs",
            X86.X86_REG_SS: "ss", X86.X86_REG_DS: "ds", X86.X86_REG_ES: "es"}

CC = {
    "o": "CC_O", "no": "CC_NO", "b": "CC_B", "c": "CC_B", "nae": "CC_B",
    "ae": "CC_AE", "nb": "CC_AE", "nc": "CC_AE", "e": "CC_E", "z": "CC_E",
    "ne": "CC_NE", "nz": "CC_NE", "be": "CC_BE", "na": "CC_BE", "a": "CC_A",
    "nbe": "CC_A", "s": "CC_S", "ns": "CC_NS", "p": "CC_P", "pe": "CC_P",
    "np": "CC_NP", "po": "CC_NP", "l": "CC_L", "nge": "CC_L", "ge": "CC_GE",
    "nl": "CC_GE", "le": "CC_LE", "ng": "CC_LE", "g": "CC_G", "nle": "CC_G",
}


class Op:
    __slots__ = ("kind", "size", "reg", "high", "mem", "imm")

    def __init__(self, kind, size, reg=None, high=False, mem=None, imm=None):
        self.kind = kind
        self.size = size
        self.reg = reg
        self.high = high
        self.mem = mem
        self.imm = imm


class Recompiler(fpu_translate.FpuTranslator, translate_extra.ExtraTranslator):
    def __init__(self, pe, prefix, base=None):
        self.pe = pe
        self.prefix = prefix
        # guest base this module is mapped at; absolute addresses are baked into
        # the generated code, so no run-time rebasing is needed
        self.base = base if base is not None else pe.image_base
        self.cfg = CfgBuilder(pe)
        self.cfg.sweep()
        self.stats = {"insns": 0, "unsupported": {}}
        self._build_functions()
        self._bind_imports()

    def A(self, rva):
        """Image-relative address -> absolute guest address."""
        return self.base + rva

    # ------------------------------------------------------------- CFG
    def _build_functions(self):
        pe = self.pe
        base = pe.image_base
        starts = set(self.cfg.block_starts)
        call_targets = set()
        for rva, (raw, insn) in self.cfg.insns.items():
            if insn.mnemonic in ("call", "jmp") and insn.operands and \
                    insn.operands[0].type == X86.X86_OP_IMM:
                t = insn.operands[0].imm - base
                if insn.mnemonic == "call":
                    call_targets.add(t)
        cand = set(call_targets)
        for rva, (raw, insn) in self.cfg.insns.items():
            if insn.mnemonic in ("call", "jmp") and insn.operands and \
                    insn.operands[0].type == X86.X86_OP_IMM:
                cand.add(insn.operands[0].imm - base)
        cand.add(pe.entry - base)
        for e in pe.exports:
            if e["rva"]:
                cand.add(e["rva"])
        for imp in pe.imports:
            if imp["ilt_rva"] is None and imp["iat_rva"]:
                cand.add(imp["iat_rva"])
        # Calls may return to any instruction, and the generated code resumes by
        # dispatching to the return address, so every post-call address must be
        # a block start (a `case` in the enclosing function).  These are *not*
        # function entries: they stay inside the function that contains them.
        extra_blocks = set()
        for rva, (raw, insn) in self.cfg.insns.items():
            if insn.mnemonic == "call":
                # a callee returns by dispatching to the instruction after the
                # call, which therefore needs its own case
                extra_blocks.add(rva + len(raw))
            elif insn.mnemonic.startswith("j") and insn.operands and \
                    insn.operands[0].type == X86.X86_OP_IMM:
                # intra-function branch targets are dispatched to as well
                t = insn.operands[0].imm - self.pe.image_base
                extra_blocks.add(t)
        # C++ virtual calls go through vtables, so methods reachable only
        # through a pointer need to be discovered from the data sections.
        vtable_entries = self._scan_code_pointer_tables()
        cand |= vtable_entries
        jump_table_entries = self._scan_jump_tables()
        cand |= jump_table_entries
        # functions that install an SEH frame are reached only from the unwind
        # machinery, so the call graph never sees them
        seh_entries = self._scan_seh_prologues()
        cand |= seh_entries
        # addresses the static scans cannot reach, recorded in srec/roots.txt
        extra_roots = self._load_extra_roots()
        cand |= extra_roots
        # MSVC exception funclets (`push offset __ehhandler$Func` in a prologue) and
        # other handler tables are referenced only from data, so root them here.
        push_targets = set()
        for rva, (raw, insn) in self.cfg.insns.items():
            if insn.mnemonic != "push" or not insn.operands:
                continue
            op = insn.operands[0]
            if op.type != X86.X86_OP_IMM:
                continue
            t = op.imm - self.pe.image_base
            if self.cfg.text_lo <= t < self.cfg.text_hi:
                push_targets.add(t)
        cand |= push_targets
        # Only direct call targets and exported functions are certainly code; every
        # other candidate must align with the host block's instruction boundaries.
        certain = set()
        for e in pe.exports:
            if e["rva"]:
                certain.add(e["rva"])
        for rva, (raw, insn) in self.cfg.insns.items():
            if insn.mnemonic == "call" and insn.operands and \
                    insn.operands[0].type == X86.X86_OP_IMM:
                certain.add(insn.operands[0].imm - self.pe.image_base)
        self.certain_starts = certain | seh_entries
        # Block starts whose decode we *know* is code, independent of the linear
        # sweep: exports, the PE entry point, direct call targets, SEH prologues
        # and the explicit roots in roots.txt.  `_validate_block_boundaries` uses
        # this set as the authority for the instruction-boundary table.  It is
        # deliberately not `certain_starts`: that set is widened by
        # _root_late_blocks with every branch target, including targets that a
        # data decode produced, and such a target is exactly what the validation
        # must be able to reject.
        self.trusted_starts = (set(certain) | seh_entries | extra_roots |
                               {pe.entry - base})
        # candidate real function entries; never dropped by the boundary check
        self.func_candidates = set(cand)
        # every candidate entry must also start its own block (the PE entry point
        # can follow an unconditional jump that the sweep folded into it).
        self._ensure_block_starts(cand | extra_blocks)
        # blocks created by that pass may branch to code nobody rooted yet
        self._root_late_blocks()
        # the sweep decodes data between functions as code; reject block starts
        # that fall strictly inside an instruction of trusted code (see the
        # docstring of _validate_block_boundaries for 0xEA0B4 / 0xC59C).
        for _round in range(2):
            self._validate_block_boundaries()
            self._root_late_blocks()
        self._validate_block_boundaries()
        # capload-agent (task-15): every call's return address must be a case;
        # a function entry the linear sweep misdecoded can hide a call whose
        # return address never became a block start (GameClasses 0x1017C95E).
        self._ensure_call_returns()
        starts = set(self.cfg.block_starts)
        func_owner = {}
        self.func_blocks = {}
        self.func_starts = []
        # every direct call target becomes a function entry, even if the sweep
        # never marked it block-aligned; the block containing it is split.
        cand_blocks = set()
        for t in sorted(cand):
            if t < self.cfg.text_lo or t >= self.cfg.text_hi:
                continue
            self.func_blocks[t] = []
            self.func_starts.append(t)
            if t in self.cfg.blocks:
                cand_blocks.add(t)
        cur = None
        for bs in sorted(self.cfg.blocks):
            if bs in cand_blocks:  # a function entry owns this block
                cur = bs
            if cur is None:
                continue
            if bs != cur:
                self.func_blocks[cur].append(bs)
            func_owner[bs] = cur
        self.func_owner = func_owner
        self.func_starts = sorted(set(self.func_starts))

    # MSVC opens a function that installs an exception frame with
    #   push -1 ; push <handler> ; mov eax, fs:[0] ; push eax ; mov fs:[0], esp
    # Such functions are reached from the unwind machinery, never from a call, so
    # the call graph cannot find them -- the byte pattern can.
    # `push ebp; mov ebp, esp` may precede the frame setup; when it does it is part of the
    # function entry, so the match must start there.
    _SEH_PROLOGUE = re.compile(
        b"(?:\x55\x8b\xec)?\x6a\xff\x68....\x64\xa1\x00\x00\x00\x00"
        b"\x50\x64\x89\x25\x00\x00\x00\x00", re.DOTALL)

    def _load_extra_roots(self):
        """RVAs listed in srec/roots.txt for this module (explicit coverage)."""
        path = os.path.join(os.path.dirname(os.path.abspath(__file__)), "roots.txt")
        if not os.path.exists(path):
            return set()
        want = os.path.basename(getattr(self.pe, "path", "") or "")
        out = set()
        for line in io.open(path, encoding="utf-8"):
            line = line.split("#", 1)[0].strip()
            if not line:
                continue
            parts = line.split()
            if len(parts) < 2:
                continue
            mod, addr = parts[0], parts[1]
            if want and os.path.basename(mod).lower() != want.lower():
                continue
            try:
                out.add(int(addr, 16))
            except ValueError:
                continue
        return out

    def _scan_seh_prologues(self):
        """Code RVAs whose function installs an SEH frame (found by pattern)."""
        found = set()
        for sec in self.pe.sections:
            name = sec["name"]
            if isinstance(name, bytes):
                name = name.decode("latin-1")
            # code also lives outside .text (the BINK blob is one), and the prologue
            # pattern is specific enough that the section name should not decide
            data = self.pe.data[sec["rawptr"]:sec["rawptr"] + sec["rawsize"]]
            for m in self._SEH_PROLOGUE.finditer(data):
                found.add(sec["vaddr"] + m.start())
        return found

    def _scan_jump_tables(self, max_entries=512):
        """Case labels of switch jump tables (`jmp [reg*4 + table]`).

        Only tables whose base address lies inside this image are considered, and
        enumeration stops at the first slot that does not point into .text.
        """
        pe = self.pe
        # candidates may live in any section (the BINK blob is executable code too)
        lo, hi = self.cfg.text_lo, self.cfg.text_hi
        for sec in self.pe.sections:
            if sec["rawsize"]:
                lo = min(lo, sec["vaddr"])
                hi = max(hi, sec["vaddr"] + sec["rawsize"])
        base = pe.image_base
        out = set()
        seen_tables = set()
        for rva, (raw, insn) in self.cfg.insns.items():
            if insn.mnemonic not in ("jmp", "call") or not insn.operands:
                continue
            op = insn.operands[0]
            if op.type != X86.X86_OP_MEM:
                continue
            mem = op.mem
            if not mem.index or mem.scale != 4:
                continue
            table_rva = mem.disp - base if mem.disp >= base else mem.disp
            if not (0 <= table_rva < pe.size_image) or table_rva in seen_tables:
                continue
            seen_tables.add(table_rva)
            for i in range(max_entries):
                off = table_rva + i * 4
                if off + 4 > pe.size_image:
                    break
                v = struct.unpack_from("<I", pe.mem, off)[0]
                rel = v - base
                if not (lo <= rel < hi):
                    break
                out.add(rel)
        return out

    def _scan_code_pointer_tables(self, min_run=3):
        """Candidate function entries taken from vtables / jump tables.

        Scans the initialised data sections for aligned runs of at least
        `min_run` pointers into .text.  Returns image-relative addresses.
        """
        pe = self.pe
        lo, hi = self.cfg.text_lo, self.cfg.text_hi
        base = pe.image_base
        out = set()
        for sec in pe.sections:
            name = sec["name"]
            if name == ".text" or not (sec["chars"] & 0x40000000):  # readable data
                continue
            raw = bytes(pe.mem[sec["vaddr"]:sec["vaddr"] + sec["rawsize"]])
            n = len(raw) // 4
            run = []
            for i in range(n):
                v = struct.unpack_from("<I", raw, i * 4)[0]
                rel = v - base
                if lo <= rel < hi:
                    run.append(rel)
                else:
                    if len(run) >= min_run:
                        out.update(run)
                    run = []
            if len(run) >= min_run:
                out.update(run)
        return out

    def _is_instruction_boundary(self, start, end, target):
        """True when `target` sits exactly on an instruction boundary of the
        block decoded from `start`."""
        cur = start
        guard = 0
        while cur < end and guard < 100000:
            if cur == target:
                return True
            d = self.cfg.decode(cur)
            if d is None:
                return False
            raw, _insn = d
            if not raw:
                return False
            cur += len(raw)
            guard += 1
        return cur == target

    def _collect_branch_targets(self):
        """Direct branch targets of every block currently known, plus the
        return address after every call.

        capload-agent (task-15): a `call` can sit in a block whose decode is
        not the linear sweep's (a function entry the sweep misdecoded; e.g.
        GameClasses 0x1017C951, where the sweep read 0x1017C958 as `or al,ch`
        and swallowed the `call`'s E8 opcode at 0x1017C959).  Its return
        address (0x1017C95E) is then absent from extra_blocks and never became
        a block start, so the callee's `ret` dispatched to a pc with no case
        ("dispatch to unmapped code: 0x1617c95e").  Every call's return
        address must therefore be collected too; _ensure_call_returns()
        enforces it as a fixpoint after the CFG passes.
        """
        targets = set()
        lo, hi = self.cfg.text_lo, self.cfg.text_hi
        for bs in list(self.cfg.blocks):
            bstart, bend = self.cfg.blocks[bs]
            cur = bstart
            while cur < bend:
                rec = self.cfg.decode(cur)
                if rec is None:
                    break
                raw, insn = rec
                nxt = cur + len(raw)
                if insn.mnemonic == "call":
                    if lo <= nxt < hi:
                        targets.add(nxt)      # return address (callee resumes here)
                if insn.operands and insn.operands[0].type == X86.X86_OP_IMM and \
                        (insn.mnemonic == "call" or insn.mnemonic.startswith("j")):
                    t = insn.operands[0].imm - self.pe.image_base
                    if lo <= t < hi:
                        targets.add(t)
                cur = nxt
        return targets

    def _root_late_blocks(self, rounds=8):
        """Repeat: root branch targets of blocks created after the first pass."""
        for _ in range(rounds):
            targets = self._collect_branch_targets()
            new = {t for t in targets if t not in self.cfg.block_starts}
            if not new:
                break
            self.certain_starts |= new
            self._ensure_block_starts(new)

    def _ensure_call_returns(self, rounds=8):
        """Fixpoint: every `call` decoded in any block must have its return
        address as a block start (capload-agent, task-15).

        _ensure_block_starts can drop a late target that sits in the middle of
        another block's decode (the 0x1004C8BB guard: never truncate a host at
        a non-boundary target).  That rule is right for a *branch* target of a
        data-decoded junk block, but a call's return address is always real
        code and SREC_DO_CALL resumes there unconditionally.  So: split the
        containing block when the return address lies on its instruction
        boundary, otherwise give the return address its own block from its own
        decode (without touching the host).  A block that was misdecoded by the
        sweep must not hide its call's return address.
        """
        lo, hi = self.cfg.text_lo, self.cfg.text_hi
        for _ in range(rounds):
            missing = set()
            for bs in list(self.cfg.blocks):
                bstart, bend = self.cfg.blocks[bs]
                cur = bstart
                while cur < bend:
                    rec = self.cfg.decode(cur)
                    if rec is None:
                        break
                    raw, insn = rec
                    nxt = cur + len(raw)
                    if insn.mnemonic == "call" and lo <= nxt < hi and \
                            nxt not in self.cfg.blocks:
                        missing.add(nxt)
                    cur = nxt
            if not missing:
                break
            added = set()
            for t in sorted(missing):
                if t in self.cfg.blocks:
                    continue
                host = None
                for bs in sorted(self.cfg.blocks):
                    s, e = self.cfg.blocks[bs]
                    if s < t < e and self._is_instruction_boundary(s, e, t):
                        host = bs
                        break
                if host is not None:
                    s, e = self.cfg.blocks[host]
                    end = self.cfg.decode_block(t)
                    if end is None or end <= t or end > e:
                        end = e
                    self.cfg.blocks[host] = (s, t)
                    self.cfg.blocks[t] = (t, end)
                else:
                    end = self.cfg.decode_block(t)
                    if end is None or end <= t:
                        continue
                    self.cfg.blocks[t] = (t, end)
                self.cfg.block_starts.add(t)
                added.add(t)
            if not added:
                break
            self.certain_starts |= added

    def _ensure_block_starts(self, targets):
        """Make sure every candidate entry starts a block of its own.

        The linear sweep decodes a whole stretch up to the next ret/jmp, so a
        function entry that directly follows an unconditional jump (the PE
        entry point does, see 0x45c58d: ret / 0x45c58e: push ebp) would be
        swallowed by the preceding block and never land in a function.
        """
        lo, hi = self.cfg.text_lo, self.cfg.text_hi
        # candidates may live in any section (the BINK blob is executable code too)
        for sec in self.pe.sections:
            if sec["rawsize"]:
                lo = min(lo, sec["vaddr"])
                hi = max(hi, sec["vaddr"] + sec["rawsize"])
        blocks = self.cfg.blocks
        for t in sorted(targets):
            if t < lo or t >= hi or t in blocks:
                continue
            host = None
            for bs in sorted(blocks):
                s, e = blocks[bs]
                if s < t < e:
                    host = bs
                    break
            if host is None:
                # the entry was never swept (it hides behind data or padding):
                # decode a fresh block here so the function becomes real code
                ROOT_DECODE_BUDGET = 8192
                budget = (ROOT_DECODE_BUDGET
                          if t in getattr(self, "certain_starts", ()) else 512)
                end = self.cfg.decode_block(t, max_instr=budget)
                if end is not None:
                    blocks[t] = (t, end)
                    self.cfg.block_starts.add(t)
                continue
            s, e = blocks[host]
            # A target that is not even the start of a decodable instruction cannot
            # be an entry point, so it must not split the host block - not even when
            # it is a "certain" start.  Such targets come from *data* that the linear
            # sweep or a jump-table/vtable scan decoded as code: MCCDyn 0xC59C is a
            # `jne` target inside the data right after a real `ret 0xc`, and splitting
            # block 0xC581 there produced blocks[0xC581] = (0xC581, 0xC59C) although
            # the instruction at 0xC595 (`mov [esp+0x34],-1`, 8 bytes) really ends at
            # 0xC59D.  The translated block then fell through into 0xC59C - the middle
            # of an immediate - which is the observed "TRAP at 0x1200c59c" and the
            # last thing between the port and the campaign GUI.  Nothing decodable is
            # lost: real entries always decode.
            if self.cfg.decode(t) is None:
                continue
            # A jump-table entry may be a data dword that merely looks like
            # code, and a branch target of a data-decoded block may be a byte
            # inside a real instruction.  "Trust certain_starts" cannot be the
            # answer: certainty is itself collected from blocks that may have
            # been decoded from data.  The authority is the host block's own
            # decode when the host is *trusted* code (an export, the PE entry
            # point, a direct call target, an SEH prologue or an explicit root,
            # see trusted_starts).
            trusted = getattr(self, "trusted_starts", ())
            if not self._is_instruction_boundary(s, e, t):
                if s in trusted and t not in trusted:
                    # Same family as the MCCDyn 0xC59C refusal above, one level
                    # further on: 0xEA0B4 *does* decode (as `cmpsd`), just from
                    # the wrong alignment - it is the third byte of the real
                    # `push 0x1013A77A` at 0xEA0B2 (GameWorld SEH prologue at
                    # 0xEA0B0), reached from the data the sweep decoded at
                    # 0xEA07F..0xEA0AB.  A block start strictly inside a real
                    # instruction is never emitted: the bogus block is dropped.
                    continue
                # `t` is not an instruction boundary of the host block.  Never
                # TRUNCATE the host at such a target (capload-agent, task-8):
                # the data decoded after a function's `ret` often contains a
                # bogus `jcc` whose short target lands inside a real
                # instruction.  GameClasses 0x1004C8E0..0x1004C8F5 is data
                # (unwind/jump table) decoded as code; its `1004C8F4: jo
                # 1004C8BB` (bytes 70 C4) targeted the middle of the real
                # `1004C8BA: mov ecx, ebx` (8B CB) inside the block after
                # `call 10045465`.  Truncating block 0x1004C8B8 at 0x1004C8BB
                # emitted `push 9; mov ecx,ebx; jmp 0x1004C8BB`, and the block
                # at 0x1004C8BB decoded the second byte CB as `retf`, which
                # popped the pushed 9 into PC -> "dispatch to null-ish pc 0x9"
                # after STL01_01 on the new-game path.
                # A real function entry (func_candidates: export/call target/
                # SEH/root/vtable/jump-table) still deserves its own block;
                # give it one from its own decode without touching the host.
                # Any other late branch target (from a data-decoded block) is
                # dropped.
                if t in getattr(self, "func_candidates", ()):
                    end = self.cfg.decode_block(t)
                    if end is not None:
                        blocks[t] = (t, end)
                        self.cfg.block_starts.add(t)
                continue
            blocks[host] = (s, t)
            blocks[t] = (t, e)
            self.cfg.block_starts.add(t)

    # -----------------------------------------------------------------------
    # Interior block-start rule (same family as the 0xC59C refusal above).
    #
    # A block start must never fall strictly inside an already-decoded
    # instruction.  The linear sweep decodes *everything* in an executable
    # section, including the data that sits between functions.  A bogus
    # instruction in that data can end in the middle of a real instruction of
    # the following function: in GameWorld the data decode at 0xEA0B1
    # (`jmp [eax+0x7a]`, bytes FF 68 7A) ends at 0xEA0B4, which is the third
    # byte of the real `push 0x1013A77A` at 0xEA0B2 (bytes 68 7A A7 13 10).
    # The sweep starts a block at 0xEA0B4; when the real entry 0xEA0B0 (an SEH
    # prologue found by _scan_seh_prologues, so a trusted start) then splits the
    # bogus host block, the new block inherits the bogus host end 0xEA0B4, and
    # the emitter truncates the 5-byte push and dispatches into the middle of
    # its immediate: the observed "TRAP at 0x180EA0B4".  The bogus block at
    # 0xEA0B4 itself decodes as `cmpsd` and traps as well.
    #
    # The undecodable-target guard in _ensure_block_starts cannot see this case,
    # because 0xEA0B4 *does* decode (from the wrong alignment).  The general
    # test is geometric instead: decoding is linear, so for every trusted block
    # the instruction-boundary table says exactly which addresses can start an
    # instruction.  Any other block start that falls inside that table is not
    # real code; it is dropped and, if bytes follow the containing instruction,
    # the block it used to begin is re-created at that instruction's end.  The
    # trusted block's own end is then re-decoded, so a split that inherited a
    # bogus end stops at a real boundary (0xEA0B0 now ends at 0xEA0B7, the real
    # end of the push) instead of truncating an instruction.
    #
    # Block starts that are real function-entry candidates (`func_candidates`:
    # direct calls, exports, SEH/root addresses, push/vtable/jump-table code
    # pointers) are never dropped: if one is interior, the *trusted* side ran
    # through inline data, which is what decode_block's "second chance" is for.
    # -----------------------------------------------------------------------
    def _validate_block_boundaries(self, rounds=3):
        """Drop/relocate block starts that fall inside decoded instructions."""
        blocks = self.cfg.blocks
        block_starts = self.cfg.block_starts
        budget = 8192
        protected = getattr(self, "func_candidates", set())
        trusted = getattr(self, "trusted_starts", set())
        for _round in range(rounds):
            starts_sorted = sorted(blocks)
            repairs = {}
            for s in sorted(b for b in blocks if b in trusted):
                # authoritative instruction stream of this block; stops at the
                # first real block start or terminator
                end = self.cfg.decode_block(s, max_instr=budget)
                if end is None or end <= s:
                    continue
                bounds = []
                cur = s
                guard = 0
                while cur < end and guard <= budget:
                    d = self.cfg.decode(cur)
                    if d is None or not d[0]:
                        break
                    bounds.append(cur)
                    cur += len(d[0])
                    guard += 1
                if cur < end:
                    continue          # incomplete walk: do not judge
                lo = bisect.bisect_right(starts_sorted, s)
                hi = bisect.bisect_left(starts_sorted, end)
                for t in starts_sorted[lo:hi]:
                    if t in trusted or t in protected:
                        continue
                    i = bisect.bisect_right(bounds, t) - 1
                    if i < 0 or bounds[i] == t:
                        continue      # exactly on an instruction boundary
                    d = self.cfg.decode(bounds[i])
                    if d is None or not d[0]:
                        continue
                    instr_end = bounds[i] + len(d[0])
                    if instr_end > t:
                        repairs[t] = instr_end
            if not repairs:
                break
            removed = set(repairs)
            for t in sorted(repairs):
                old = blocks.pop(t, None)
                block_starts.discard(t)
                if old is None:
                    continue
                new_start = repairs[t]
                if new_start >= old[1] or new_start in blocks:
                    continue          # nothing left after the instruction
                ne = self.cfg.decode_block(new_start, max_instr=budget)
                if ne is None or ne < new_start:
                    ne = old[1]
                blocks[new_start] = (new_start, ne)
                block_starts.add(new_start)
            # a host block that was split at a removed start now ends inside an
            # instruction; re-decode it so it ends on a real boundary
            for s, (bs, be) in list(blocks.items()):
                if be not in removed:
                    continue
                ne = self.cfg.decode_block(bs, max_instr=budget)
                if ne is not None and ne > bs:
                    blocks[s] = (bs, ne)
        # Every trusted block ends where its own decode says it does.  In the
        # 0xEA0B4 case the repaired start is 0xEA0B7, so decode_block(0xEA0B0)
        # stops there: f_gameworld_ea0b0 now ends its block at 0xEA0B7.
        for s in sorted(b for b in blocks if b in trusted):
            ne = self.cfg.decode_block(s, max_instr=budget)
            if ne is not None and ne > blocks[s][1]:
                blocks[s] = (s, ne)

    def _bind_imports(self):
        self.iat_to_import = {}
        for imp in self.pe.imports:
            dll = imp["dll"].lower().split(".")[0]
            nm = imp["name"] or ("ord_%d" % imp["ordinal"])
            nm = nm.replace("@", "_").replace("?", "_").replace("$", "_")
            self.iat_to_import[imp["iat_rva"]] = "win_%s_%s" % (dll.replace("-", "_"), nm)

    # -------------------------------------------------------- operands
    def op(self, insn, o, size=None):
        base = self.pe.image_base
        imgsz = self.pe.size_image
        if o.type == X86.X86_OP_REG:
            r = o.reg
            if r in GPR32_BY_CS:
                return Op("reg", 4, reg=GPR32_BY_CS[r])
            if r in REG8_LOW:
                return Op("reg", 1, reg=REG8_LOW[r])
            if r in REG8_HIGH:
                return Op("reg", 1, reg=REG8_HIGH[r], high=True)
            if r in REG16:
                return Op("reg", 2, reg=REG16[r])
            raise Unsupported("reg:" + insn.reg_name(r))
        if o.type == X86.X86_OP_IMM:
            v = o.imm & 0xFFFFFFFF
            if base <= v < base + imgsz:
                return Op("imgimm", size or o.size or 4, imm=v - base)
            return Op("imm", size or o.size or 4, imm=v)
        if o.type == X86.X86_OP_MEM:
            m = o.mem
            disp = m.disp & 0xFFFFFFFF
            # an absolute address inside this module must follow the module to
            # its assigned base, exactly like the loader's relocation pass
            rel = self.base - base
            if rel and base <= disp < base + imgsz:
                disp = (disp + rel) & 0xFFFFFFFF
            return Op("mem", size or o.size, mem=dict(
                seg=SEG_REGS.get(m.segment),
                base=GPR32_BY_CS.get(m.base),
                index=GPR32_BY_CS.get(m.index),
                scale=m.scale or 1, disp=disp))
        raise Unsupported("operand-type-%d" % o.type)

    def addr(self, mem):
        parts = []
        disp = mem.get("disp", 0)
        if mem.get("seg") == "gs":
            parts.append("(cpu->gs_base + 0x%xu)" % disp if disp else "cpu->gs_base")
            disp = 0
        elif mem.get("seg") == "fs":
            parts.append("(cpu->fs_base + 0x%xu)" % disp if disp else "cpu->fs_base")
            disp = 0
        if mem.get("base") is not None:
            parts.append(g(mem["base"]))
        if mem.get("index") is not None:
            idx = g(mem["index"])
            if mem["scale"] != 1:
                idx += " * %d" % mem["scale"]
            parts.append(idx)
        if disp or not parts:
            parts.append("0x%xu" % disp)
        return "(" + " + ".join(parts) + ")"

    def rd(self, o, size=None):
        """Expression for the (zero/sign-extended to 32 bit) value of O."""
        sz = size or o.size
        if o.kind == "imm":
            return "0x%xu" % o.imm if o.imm < 0x80000000 else "((uint32_t)%d)" % (
                o.imm - 0x100000000)
        if o.kind == "imgimm":
            return "0x%xu" % (self.base + o.imm)
        if o.kind == "reg":
            if sz == 4:
                return g(o.reg)
            if sz == 2:
                return "(uint32_t)(%s & 0xFFFFu)" % g(o.reg)
            if sz == 1:
                if o.high:
                    return "(uint32_t)((%s >> 8) & 0xFFu)" % g(o.reg)
                return "(uint32_t)(%s & 0xFFu)" % g(o.reg)
        if o.kind == "mem":
            fmt = {1: "LD8(cpu, %s)", 2: "LD16(cpu, %s)", 4: "LD32(cpu, %s)"}.get(sz)
            if fmt is None:
                raise Unsupported("load-%d" % sz)
            return fmt % self.addr(o.mem)
        raise Unsupported("read-%d" % sz)

    def wr(self, o, val, size=None):
        sz = size or o.size
        if o.kind == "reg":
            if sz == 4:
                return "%s = (uint32_t)(%s);" % (g(o.reg), val)
            if sz == 2:
                return "%s = (%s & 0xFFFF0000u) | ((uint32_t)(%s) & 0xFFFFu);" % (
                    g(o.reg), g(o.reg), val)
            if o.kind == "reg" and sz == 1:
                if o.high:
                    return "%s = (%s & 0xFFFF00FFu) | (((uint32_t)(%s) & 0xFFu) << 8);" % (
                        g(o.reg), g(o.reg), val)
                return "%s = (%s & 0xFFFFFF00u) | ((uint32_t)(%s) & 0xFFu);" % (
                    g(o.reg), g(o.reg), val)
        if o.kind == "mem":
            fn = {1: "ST8", 2: "ST16", 4: "ST32"}.get(sz)
            if not fn:
                raise Unsupported("write-%d" % sz)
            return "%s(cpu, %s, %s);" % (fn, self.addr(o.mem), val)
        raise Unsupported("write-kind")

    # -------------------------------------------------------- generator
    # A refusal must never look like success.  SREC_TRAP_OP logs the guest
    # address *and* the opcode bytes that were refused, so a run that stops here
    # names the exact instruction; the old bare `SREC_TRAP(cpu, addr)` only named
    # the address (and a translated-to-nothing body would have looked like a
    # successful no-op in the render path - see docs/evidence/translator_audit.md).
    TRAP_OP_BYTES = 8

    def trap_op(self, rva, raw=None):
        """Loud trap statement: guest address + up to 8 refused opcode bytes."""
        if raw is None:
            raw = bytes(self.pe.mem[rva:rva + self.TRAP_OP_BYTES]) \
                if 0 <= rva < len(self.pe.mem) else b""
        raw = (bytes(raw) + b"\0" * self.TRAP_OP_BYTES)[:self.TRAP_OP_BYTES]
        return "SREC_TRAP_OP(cpu, 0x%xu, %s);" % (
            self.A(rva), ", ".join("0x%02x" % b for b in raw))

    def stub_function(self, start):
        name = "%s_%x" % (self.prefix, start)
        return name, ("/* stub 0x%X: no decodable block at this entry */\n"
                      "void %s(cpu_t *cpu) { %s }"
                      % (self.base + start, name, self.trap_op(start))), start

    MAX_BLOCKS_PER_FUNCTION = 0   # 0 = emit every block of an entry in one switch.
                                  # Splitting by 10 lost late-added blocks (their case landed in
                                  # a later part while the dispatch table pointed at part 0, which
                                  # trapped at run time: TRAP at 0x463104 / 0x415eac on device).

    def function_blocks(self, start):
        """Ordered blocks of one entry: the entry itself, then its followers."""
        if start not in self.func_blocks or start not in self.cfg.blocks:
            return [start]
        return [start] + [b for b in self.func_blocks[start]
                          if b != start and b in self.cfg.blocks]

    def function_part_count(self, start):
        n = len(self.function_blocks(start))
        m = self.MAX_BLOCKS_PER_FUNCTION
        if not m:                      # no splitting: one function holds every block
            return 1
        return max(1, (n + m - 1) // m)

    def gen_function(self, start):
        """(name, source, extra) for the first part of an entry."""
        return self.gen_function_part(start, 0)

    def gen_function_part(self, start, part=0):
        """(name, source, extra) for one part of an entry.

        `MAX_BLOCKS_PER_FUNCTION` is not used by default: block-level splitting is
        unnecessary now that oversized *files* are split at compile time.
        """
        blocks = self.function_blocks(start)
        per = self.MAX_BLOCKS_PER_FUNCTION
        piece = blocks[part * per:(part + 1) * per] if per else blocks
        if not piece or start not in self.cfg.blocks:
            name, src, extra = self.stub_function(start)
            if part:
                name = "%s_p%d" % (name, part)
            return name, src, extra
        suffix = "" if part == 0 else "_p%d" % part
        name = "%s_%x%s" % (self.prefix, start, suffix)
        out = []
        out.append("/* guest 0x%X%s */ void %s(cpu_t *cpu)"
                   % (self.base + start, suffix, name))
        out.append("{")
        out.append("  switch (cpu->pc) {")
        for bs in piece:
            bstart, bend = self.cfg.blocks[bs]
            out.append("  case 0x%xu:" % self.A(bstart))
            cur = bstart
            terminated = False
            while cur < bend:
                rec = self.cfg.decode(cur)
                if rec is None:
                    out.append("    " + self.trap_op(cur))
                    break
                raw, insn = rec
                try:
                    stmts = self.trans(cur, raw, insn)
                except Unsupported as e:
                    self._unsupported(str(e), cur, insn)
                    stmts = [self.trap_op(cur, raw)]
                if os.environ.get("SREC_COMMENTS", "1") == "1":
                    out.append("    /* %X: %s %s */" % (cur + self.pe.image_base,
                                                        insn.mnemonic, insn.op_str))
                for st in stmts:
                    out.append("    " + st)
                if any(st.startswith("SREC_RET") or st.startswith("SREC_JUMP")
                       or st.startswith("SREC_DO_CALL") or st.startswith("SREC_TRAP")
                       for st in stmts):
                    terminated = True
                    break
                cur += len(raw)
            if not terminated:
                # Fall through to where the last decoded instruction really ends.
                # A CFG block that was truncated in the middle of an instruction
                # (`cur > bend`, see the undecodable-target guard in
                # _ensure_block_starts) must not dispatch to the truncated address:
                # that address is not an instruction boundary and lands in the
                # middle of an immediate, i.e. a guaranteed TRAP.
                if cur != bend and cur in self.cfg.blocks:
                    out.append("    cpu->pc = 0x%xu; SREC_JUMP(cpu);" % self.A(cur))
                elif bend in self.cfg.blocks:
                    out.append("    cpu->pc = 0x%xu; SREC_JUMP(cpu);" % self.A(bend))
                else:
                    out.append("    " + self.trap_op(bstart))
            out.append("    break;")
        out.append("  default: SREC_TRAP(cpu, cpu->pc);")
        out.append("  }")
        out.append("}")
        return name, "\n".join(out), start

    def _branch_target(self, target_abs):
        """Classify a direct branch target.

        Returns ("local", rva) inside this module's text, ("stub", rva) for a
        known-but-undecoded local address, or ("foreign", absolute) for code in
        another module (or outside the image, which is always a bug).
        """
        rel = target_abs - self.pe.image_base
        lo, hi = self.cfg.text_lo, self.cfg.text_hi
        if lo <= rel < hi:
            return ("stub", rel) if self._is_stub(rel) else ("local", rel)
        return ("foreign", target_abs)

    def _is_stub(self, rel):
        return rel not in self.func_blocks

    def _unsupported(self, what, rva, insn=None):
        d = self.stats["unsupported"].setdefault(what, {"count": 0, "first": []})
        d["count"] += 1
        if len(d["first"]) < 3:
            d["first"].append("%X %s %s" % (rva + self.pe.image_base,
                                            insn.mnemonic if insn else "",
                                            insn.op_str if insn else ""))

    # ------------------------------------------------------ translation
    def trans(self, rva, raw, insn):
        m = insn.mnemonic
        ops = insn.operands
        nxt = rva + len(raw)
        # segment-register moves must be intercepted before the generic decoder,
        # which has no meaning for es/cs/ss/ds/fs/gs operands.
        if ops and ops[0].type == X86.X86_OP_REG and ops[0].reg in (
                X86.X86_REG_ES, X86.X86_REG_CS, X86.X86_REG_SS,
                X86.X86_REG_DS, X86.X86_REG_FS, X86.X86_REG_GS):
            return self._seg_push("%s %s" % (m, insn.reg_name(ops[0].reg)),
                                  insn, ops)
        if m in ("jmp",):
            o = ops[0]
            if o.type == X86.X86_OP_IMM:
                kind, val = self._branch_target(o.imm)
                if kind == "foreign":
                    return ["cpu->pc = 0x%xu; SREC_RETURN_OR_DISPATCH(cpu);" % val]
                if kind == "stub":
                    return ["SREC_TAIL_DISPATCH(cpu, 0x%xu);" % self.A(val)]
                return ["cpu->pc = 0x%xu; SREC_JUMP(cpu);" % self.A(val)]
            return ["cpu->pc = %s; SREC_RETURN_OR_DISPATCH(cpu);" % self.rd(self.op(insn, o))]
        if m.startswith("j") and m != "jmp" and m[1:] in CC:
            c = CC[m[1:]]
            kind, val = self._branch_target(ops[0].imm)
            if kind == "foreign":
                return ["if (%s) { cpu->pc = 0x%xu; SREC_RETURN_OR_DISPATCH(cpu); }"
                        % (c, val)]
            if kind == "stub":
                return ["if (%s) { SREC_TAIL_DISPATCH(cpu, 0x%xu); }"
                        % (c, self.A(val))]
            # not taken: execution simply continues with the next instruction
            return ["if (%s) { cpu->pc = 0x%xu; SREC_JUMP(cpu); }" % (c, self.A(val))]
        if m == "jecxz":
            kind, val = self._branch_target(ops[0].imm)
            return ["if (cpu->ecx == 0) { cpu->pc = 0x%xu; SREC_JUMP(cpu); }" % self.A(val)]
        if m == "ret":
            n = ops[0].imm if ops else 0
            return ["SREC_RET(cpu);" if not n else
                    "srec_shadow_pop(); cpu->pc = (uint32_t)POP32(cpu); cpu->esp += %du; "
                    "SREC_JUMP(cpu);" % n]
        if m == "leave":
            return ["cpu->esp = cpu->ebp;", "cpu->ebp = (uint32_t)POP32(cpu);"]
        if m == "nop":
            return []
        if m == "wait":
            return []
        if m == "int3" and insn.bytes[:1] == b"\xcc":
            return [self.trap_op(rva, raw)]
        if m in ("int3", "int", "ud2"):
            return [self.trap_op(rva, raw)]
        if m == "push":
            o = self.op(insn, ops[0])
            if o.kind == "imm":
                sz = 2 if ops[0].size == 2 else 4
                if sz == 2:
                    return ["PUSH32(cpu, (uint32_t)(int32_t)(int16_t)%s);" % self.rd(o, 2)]
                return ["PUSH32(cpu, %s);" % self.rd(o, 4)]
            if o.size == 2:
                return ["PUSH32(cpu, (uint32_t)(int32_t)(int16_t)%s);" % self.rd(o, 2)]
            return ["PUSH32(cpu, (uint32_t)%s);" % self.rd(o, 4)]
        if m == "pop":
            o = self.op(insn, ops[0])
            if o.size == 2:
                return ["{ uint16_t v = (uint16_t)POP16(cpu);",
                        "  " + self.wr(o, "(uint32_t)v", 2), " }"]
            return [self.wr(o, "POP32(cpu)", 4)]
        if m == "call":
            o = ops[0]
            if o.type == X86.X86_OP_IMM:
                kind, val = self._branch_target(o.imm)
                if kind == "foreign":
                    tgt = "0x%xu" % val
                else:
                    tgt = "0x%xu" % self.A(val)
                return ["SREC_DO_CALL(cpu, 0x%xu, %s);" % (self.A(nxt), tgt)]
            return ["SREC_DO_CALL(cpu, 0x%xu, %s);" % (
                self.A(nxt), self.rd(self.op(insn, o)))]
        if m == "mov":
            d = self.op(insn, ops[0])
            s = self.op(insn, ops[1])
            return [self.wr(d, self.rd(s, d.size), d.size)]
        if m == "movzx":
            d = self.op(insn, ops[0])
            s = self.op(insn, ops[1])
            return [self.wr(d, self.rd(s, s.size), d.size)]
        if m == "movsx":
            d = self.op(insn, ops[0])
            s = self.op(insn, ops[1])
            e = self.rd(s, s.size)
            sg = "((int32_t)(int8_t)%s)" % e if s.size == 1 else "((int32_t)(int16_t)%s)" % e
            return [self.wr(d, "((uint32_t)%s)" % sg, d.size)]
        if m == "lea":
            d = self.op(insn, ops[0])
            src = ops[1]
            return [self.wr(d, self.addr(dict(
                seg=None, base=GPR32_BY_CS.get(src.mem.base),
                index=GPR32_BY_CS.get(src.mem.index),
                scale=src.mem.scale or 1, disp=src.mem.disp & 0xFFFFFFFF)), 4)]
        if m in ("add", "sub", "and", "or", "xor", "cmp", "test", "adc", "sbb"):
            return self.alu(m, insn, ops)
        if m in ("inc", "dec", "neg", "not"):
            return self.alu1(m, insn, ops)
        if m in ("shl", "sal", "shr", "sar", "rol", "ror", "rcl", "rcr"):
            return self.shift(m, insn, ops)
        if m == "imul":
            return self.imul(insn, ops)
        if m == "xchg":
            a = self.op(insn, ops[0])
            b = self.op(insn, ops[1])
            t = "t_%x" % rva
            return ["{ uint32_t %s = (uint32_t)%s;" % (t, self.rd(a)),
                    "  " + self.wr(a, self.rd(b)),
                    "  " + self.wr(b, t), " }"]
        if m.startswith("set") and m[3:] in CC:
            d = self.op(insn, ops[0])
            return ["{ uint32_t r = (%s) ? 1u : 0u;" % CC[m[3:]],
                    "  " + self.wr(d, "r", 1), " }"]
        if m in ("cdq",):
            return ["cpu->edx = (cpu->eax & 0x80000000u) ? 0xFFFFFFFFu : 0u;"]
        if m in ("cwde",):
            return ["cpu->eax = (uint32_t)(int32_t)(int16_t)(cpu->eax & 0xFFFFu);"]
        if m in ("cdqe",):
            raise Unsupported(m)
        if m == "cbw":
            return ["cpu->eax = (cpu->eax & 0xFFFF0000u) | (uint32_t)(int32_t)(int8_t)cpu->eax;"]
        if m == "sahf":
            return ["sahf_flags(cpu);"]
        if m == "lahf":
            return ["lahf_flags(cpu);"]
        if m.split(" ")[0] in ("push", "pop") and len(ops) == 1 and \
                ops[0].type == X86.X86_OP_REG and ops[0].reg in (
                    X86.X86_REG_ES, X86.X86_REG_CS, X86.X86_REG_SS,
                    X86.X86_REG_DS, X86.X86_REG_FS, X86.X86_REG_GS):
            return self._seg_push("%s %s" % (m, insn.reg_name(ops[0].reg)),
                                  insn, ops)
        if self._is_sse(m, insn):
            # `movsd`/`movss` are ambiguous: with two memory operands (or an
            # implicit-memory form) they are the string instruction.
            if m in ("movsd", "movss") and ops and all(
                    o.type == X86.X86_OP_MEM for o in ops):
                return self.str_op(m, insn, ops)
            return self.sse(m, insn, ops)
        if m.startswith("f") and m != "fs":
            return self.x87(m, insn, ops)
        if m in ("div", "idiv", "mul", "imul") and len(ops) == 1:
            return self._muldiv(m, insn, ops)
        if m.startswith("lock "):
            return self._locked_rmw(m, insn, ops)
        if m in ("bt", "bts", "btr", "btc"):
            return self._bit_test(m, insn, ops)
        if m in ("shld", "shrd"):
            return self._double_shift(m, insn, ops)
        if m in ("bsf", "bsr", "bswap", "cmovae", "cmovb", "cmovbe", "cmove",
                 "cmovg", "cmovge", "cmovl", "cmovle", "cmovne", "cmovno",
                 "cmovns", "cmovo", "cmovs", "cmovp", "cmovnp", "cmovna",
                 "cmovnbe", "cmovnb", "cmovnc", "cmovnz", "cmovng", "cmovnge",
                 "cmovnl", "cmovnle"):
            return self._misc_int(m, insn, ops)
        if m in ("rep movsd", "rep movsb", "rep stosd", "rep stosb", "rep movsw",
                 "rep stosw", "repne scasb", "scasb", "cmpsb", "repe cmpsb",
                 "repe cmpsd", "repe cmpsw", "movsb", "movsw", "stosb", "stosd",
                 "stosw", "lodsb", "lodsd", "scasd", "insb", "insd", "outsb",
                 "outsd"):
            return self.str_op(m, insn, ops)
        if m in ("pushad", "pushal"):
            return ["PUSH32(cpu, cpu->eax); PUSH32(cpu, cpu->ecx);",
                    "PUSH32(cpu, cpu->edx); PUSH32(cpu, cpu->ebx);",
                    "PUSH32(cpu, cpu->esp); PUSH32(cpu, cpu->ebp);",
                    "PUSH32(cpu, cpu->esi); PUSH32(cpu, cpu->edi);"]
        if m in ("popad", "popal"):
            return ["cpu->edi = (uint32_t)POP32(cpu); cpu->esi = (uint32_t)POP32(cpu);",
                    "cpu->ebp = (uint32_t)POP32(cpu); (void)POP32(cpu);",
                    "cpu->ebx = (uint32_t)POP32(cpu); cpu->edx = (uint32_t)POP32(cpu);",
                    "cpu->ecx = (uint32_t)POP32(cpu); cpu->eax = (uint32_t)POP32(cpu);"]
        if m in ("pushfd", "pushf"):
            return ["PUSH32(cpu, srec_pushf(cpu));"]
        if m in ("popfd", "popf"):
            return ["srec_popf(cpu, (uint32_t)POP32(cpu));"]
        if m in ("cld", "std", "clc", "stc", "cmc", "cli", "sti"):
            return ["srec_flag_op(cpu, %d);" % {"cld": 0, "std": 1, "clc": 2,
                                                "stc": 3, "cmc": 4, "cli": 5,
                                                "sti": 6}[m]]
        if m in ("daa", "das", "aaa", "aas", "aam", "aad", "salc", "enter",
                 "retf", "lret"):
            return self._bcd(m, insn, ops)
        if m in ("in", "out"):
            return ["/* port I/O: no host device model */ "
                    "srec_logf(\"guest port I/O at %x\\n\", (unsigned)cpu->pc);"]
        if m in ("cpuid", "rdtsc", "hlt", "int", "int1", "into",
                 "iretd", "retf", "lret", "enter", "bound", "xlatb", "loop",
                 "loope", "loopne", "jecxz", "lock dec", "lock inc", "lock add",
                 "lock or", "lock sub", "lock xadd", "daa", "das", "aaa", "aas",
                 "aam", "aad", "salc", "arpl", "lar", "sldt", "lcall", "ljmp",
                 "lds", "les", "lfs", "lgs", "lss", "invd", "wbinvd",
                 "prefetchw", "prefetchnta", "prefetcht0", "clflush", "mfence",
                 "lfence", "sfence", "bndstx", "bndldx", "sysret", "sysenter"):
            return self._rare(m, insn, ops)
        raise Unsupported(m)

    def alu(self, m, insn, ops):
        d = self.op(insn, ops[0])
        s = self.op(insn, ops[1])
        if d.kind == "imm":
            raise Unsupported(m + "-imm-dst")
        sz = d.size
        de = self.rd(d, sz)
        if s.kind == "imm" and d.size in (1, 2) and insn.operands[1].size == 4:
            se = "0x%xu" % (s.imm & ((1 << (8 * sz)) - 1))
        elif s.kind == "imm" and s.imm >= 0x80000000:
            se = "((uint32_t)(int32_t)0x%xu)" % s.imm
        else:
            se = self.rd(s, sz)
        mask = {1: "0xFFu", 2: "0xFFFFu", 4: "0xFFFFFFFFu"}[sz]
        if m == "test":
            return ["SREC_FLAGS_LOGIC(cpu, (uint32_t)(%s & %s), %d);" % (de, se, sz * 8)]
        if m in ("and", "or", "xor"):
            op = {"and": "&", "or": "|", "xor": "^"}[m]
            return ["{ uint32_t r = (uint32_t)((%s %s %s) & %s);" % (de, op, se, mask),
                    "  SREC_FLAGS_LOGIC(cpu, r, %d);" % (sz * 8),
                    "  " + self.wr(d, "r", sz) + " }"]
        if m == "cmp":
            return ["SREC_FLAGS_SUB(cpu, (uint32_t)%s, (uint32_t)%s, "
                    "(uint32_t)((%s - %s) & %s), %d);" % (de, se, de, se, mask, sz * 8)]
        if m in ("add", "adc", "sub", "sbb"):
            flags = "ADD" if m in ("add", "adc") else "SUB"
            cy = "cpu->cf" if m in ("adc", "sbb") else "0u"
            opnd = "+" if flags == "ADD" else "-"
            return ["{ uint32_t r = (uint32_t)(((uint32_t)(%s) %s ((uint32_t)(%s) + %s)) & %s);"
                    % (de, opnd, se, cy, mask),
                    "  SREC_FLAGS_%s(cpu, (uint32_t)(%s), (uint32_t)(%s), r, %d);"
                    % (flags, de, se, sz * 8),
                    "  " + self.wr(d, "r", sz), " }"]
        raise Unsupported(m)

    def alu1(self, m, insn, ops):
        d = self.op(insn, ops[0])
        sz = d.size
        de = self.rd(d, sz)
        mask = {1: "0xFFu", 2: "0xFFFFu", 4: "0xFFFFFFFFu"}[sz]
        if m == "not":
            return ["{ uint32_t r = (uint32_t)(~(%s));" % de,
                    "  " + self.wr(d, "r", sz), " }"]
        if m == "neg":
            return ["{ uint32_t r = (uint32_t)((0u - (uint32_t)(%s)) & %s);" % (de, mask),
                    "  SREC_FLAGS_SUB(cpu, 0u, (uint32_t)(%s), r, %d);" % (de, sz * 8),
                    "  " + self.wr(d, "r", sz), " }"]
        fl = "INC" if m == "inc" else "DEC"
        opn = "+" if m == "inc" else "-"
        return ["{ uint32_t r = (uint32_t)((((uint32_t)(%s) %s 1u)) & %s);" % (de, opn, mask),
                "  SREC_FLAGS_%s(cpu, (uint32_t)(%s), r, %d);" % (fl, de, sz * 8),
                "  " + self.wr(d, "r", sz), " }"]

    def shift(self, m, insn, ops):
        d = self.op(insn, ops[0])
        sz = d.size
        de = self.rd(d, sz)
        cnt = self.rd(self.op(insn, ops[1]), 1) if len(ops) > 1 else "1u"
        code = {"rol": 0, "ror": 1, "rcl": 2, "rcr": 3, "shl": 4, "sal": 4,
                "shr": 5, "sar": 6}[m]
        return ["{ uint32_t r = shift_op(cpu, %d, %s, %s, %d);" % (code, de, cnt, sz * 8),
                "  " + self.wr(d, "r", sz), " }"]

    def imul(self, insn, ops):
        if len(ops) == 1:
            o = self.op(insn, ops[0])
            src = self.rd(o, o.size)
            # ---- audit A06 (bit 9): one-operand IMUL flag authorship ---------
            # ISA (Intel SDM IMUL, F7 /5): CF and OF are set when the signed
            # product does not fit in the destination (i.e. when the upper half
            # is not the sign extension of the lower half); SF/ZF/PF/AF are
            # undefined.  The old emission called SREC_FLAGS_LOGIC on the low
            # product, which forces CF=OF=0 (so `jo`/`jc` after an overflowing
            # IMUL never fired) and stamps SF/ZF/PF from the product although
            # the ISA leaves them undefined.  207 sites in this game.
            # The two- and three-operand forms below already set CF=OF only.
            return ["{ int64_t p = (int64_t)(int32_t)cpu->eax * (int64_t)(int32_t)(%s);"
                    % src,
                    "  cpu->eax = (uint32_t)p; cpu->edx = (uint32_t)(p >> 32);",
                    "  if (!SREC_AUDIT_OLD(9)) {",
                    "    cpu->cf = cpu->of =",
                    "        ((uint64_t)p != (uint64_t)(int64_t)(int32_t)(uint32_t)p);",
                    "  } else SREC_FLAGS_LOGIC(cpu, (uint32_t)p, 32); }"]
        d = self.op(insn, ops[0])
        if len(ops) == 2:
            a = self.rd(d, d.size)
            b = self.rd(self.op(insn, ops[1]), d.size)
        else:
            a = self.rd(self.op(insn, ops[1]), d.size)
            b = self.rd(self.op(insn, ops[2]), d.size)
        return ["{ int64_t p = (int64_t)(int32_t)(%s) * (int64_t)(int32_t)(%s);" % (a, b),
                "  cpu->cf = cpu->of = ((uint32_t)(p >> 32) != ((uint32_t)p >> 31));",
                "  " + self.wr(d, "(uint32_t)p", d.size), " }"]

def main():
    if len(sys.argv) < 3:
        print("usage: srec.py <pe> <outdir>")
        return
    pe = PE(sys.argv[1])
    outdir = sys.argv[2]
    os.makedirs(outdir, exist_ok=True)
    base = os.path.splitext(os.path.basename(sys.argv[1]))[0].lower()
    rc = Recompiler(pe, "f_" + base)
    with open(os.path.join(outdir, base + ".c"), "w") as c, \
            open(os.path.join(outdir, base + ".h"), "w") as h:
        c.write('#include "srec.h"\n#include "%s.h"\n\n' % base)
        h.write('#pragma once\n#include "srec.h"\n')
        for s in rc.func_starts:
            name, src, _ = rc.gen_function(s)
            h.write("void %s(cpu_t *cpu);\n" % name)
            c.write(src + "\n\n")
    print("functions:", len(rc.func_starts), "instructions:", rc.stats["insns"])
    for k, v in sorted(rc.stats["unsupported"].items(), key=lambda kv: -kv[1]["count"])[:30]:
        print("  %-24s %6d  e.g. %s" % (k, v["count"], v["first"][:2]))


if __name__ == "__main__":
    main()
