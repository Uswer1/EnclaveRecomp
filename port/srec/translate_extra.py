"""Extra x86 translation: string operations, shifts, cmov/bsf/bswap, rare ops.

Mixin for srec.Recompiler.  All methods return C statement lists against the
runtime in runtime/srec.h.
"""
import capstone
from capstone import x86 as X

from x86_common import Unsupported, REG32

SSE_MNEMONICS = {
    "movq", "movd", "movaps", "movups", "movapd", "movupd", "movss", "movsd",
    "movhps", "movlps", "movhpd", "movlpd", "movhlps", "movlhps", "movmskps",
    "pmovmskb", "pextrw", "pinsrw", "stmxcsr", "ldmxcsr",
    "addps", "subps", "mulps", "divps", "minps", "maxps",
    "addpd", "subpd", "mulpd", "divpd", "addss", "subss", "mulss", "divss",
    "minss", "maxss", "sqrtss", "sqrtsd", "sqrtps", "sqrtpd",
    "addsd", "subsd", "mulsd", "divsd",
    "andps", "andnps", "orps", "xorps", "andpd", "andnpd", "orpd", "xorpd",
    "pand", "pandn", "por", "pxor", "shufps", "pshufd", "pshufw", "pshuflw",
    "pshufhw", "punpckhdq", "punpckldq", "punpckhwd", "punpcklwd",
    "punpckhbw", "punpcklbw", "paddb", "paddw", "paddd", "paddq", "psubb",
    "psubw", "psubd", "psubq", "pslld", "psrld", "psrad", "psllq", "psrlq",
    "psraw", "psllw", "psrlw", "packssdw", "packsswb", "packuswb",
    "pmaddwd", "pfmul", "pfadd", "pfsub", "pfsubr", "pfacc", "pfrcp",
    "pfrcpit1", "pfrcpit2", "pfrsqrt", "pfrsqit1", "pfcmpeq", "pfcmpge",
    "pfcmpgt", "pfnacc", "pfpnacc", "emms", "femms", "pswapd", "pi2fd",
    "pf2id", "cvtps2pi", "cvtpi2ps",
    "comiss", "ucomiss", "comisd", "ucomisd", "cmpss", "cmpsd", "cmpps",
    "cmppd", "cvtss2sd", "cvtsd2ss", "cvtsi2ss", "cvtsi2sd", "cvtss2si",
    "cvttss2si", "cvtsd2si", "cvttsd2si", "cvtps2pd", "cvtpd2ps", "cvtdq2ps",
    "cvttps2dq", "cvtdq2pd", "cvtpd2dq", "cvttpd2dq", "unpcklps",
    "unpckhps", "unpcklpd", "unpckhpd", "rsqrtss", "rcpss", "rsqrtps",
    "rcpps", "maskmovq", "maskmovdqu", "movntq", "movntps",
}
SSE_CMP_PREFIXES = ("cmpeq", "cmplt", "cmple", "cmpunord", "cmpneq", "cmpnlt",
                    "cmpnle", "cmpord")

CMOV = {
    "cmovo": "CC_O", "cmovno": "CC_NO", "cmovb": "CC_B", "cmovc": "CC_B",
    "cmovnae": "CC_B", "cmovae": "CC_AE", "cmovnb": "CC_AE", "cmovnc": "CC_AE",
    "cmove": "CC_E", "cmovz": "CC_E", "cmovne": "CC_NE", "cmovnz": "CC_NE",
    "cmovbe": "CC_BE", "cmovna": "CC_BE", "cmova": "CC_A", "cmovnbe": "CC_A",
    "cmovs": "CC_S", "cmovns": "CC_NS", "cmovp": "CC_P", "cmovpe": "CC_P",
    "cmovnp": "CC_NP", "cmovpo": "CC_NP", "cmovl": "CC_L", "cmovnge": "CC_L",
    "cmovge": "CC_GE", "cmovnl": "CC_GE", "cmovle": "CC_LE", "cmovng": "CC_LE",
    "cmovg": "CC_G", "cmovnle": "CC_G",
}

# instructions that need no work at all in a single-threaded guest
NOOP_OPS = {"prefetchw", "prefetchnta", "prefetcht0", "prefetch", "clflush",
            "mfence", "lfence", "sfence", "invd", "wbinvd", "pause"}
# instructions the game can legitimately reach but that have no portable meaning
TRAP_OPS = {"hlt", "int1", "into", "iretd", "sysret", "sysenter", "bndstx",
            "bndldx", "arpl", "lar", "sldt", "lcall", "ljmp", "lds", "les",
            "lfs", "lgs", "lss", "bound", "daa", "das", "aaa", "aas", "aam",
            "aad", "salc", "retf", "lret", "enter", "in", "out"}


def is_sse_mnemonic(m):
    if m in SSE_MNEMONICS:
        return True
    for p in SSE_CMP_PREFIXES:
        if m.startswith(p) and m.endswith(("ps", "ss", "pd", "sd")):
            return True
    return False


class ExtraTranslator:

    # ------------------------------------------------------------- flags etc
    def _is_sse(self, m, insn):
        return is_sse_mnemonic(m)

    def _bit_test(self, m, insn, ops):
        """bt/bts/btr/btc, register and memory (bit-string) forms."""
        base = self.op(insn, ops[0])
        bit = self.rd(self.op(insn, ops[1]), 1) if len(ops) > 1 else "0"
        if base.kind == "mem":
            addr = self.addr(base.mem)
            out = ["{ uint32_t a_ = %s; uint32_t b_ = (%s) & 31u;"
                   % (addr, bit),
                   "  uint32_t off_ = a_ + ((%s) >> 5) * 4;" % bit,
                   "  uint32_t v_ = (uint32_t)LD32(cpu, off_);",
                   "  cpu->cf = (v_ >> b_) & 1u;"]
            if m == "bts":
                out.append("  ST32(cpu, off_, v_ | (1u << b_));")
            elif m == "btr":
                out.append("  ST32(cpu, off_, v_ & ~(1u << b_));")
            elif m == "btc":
                out.append("  ST32(cpu, off_, v_ ^ (1u << b_));")
            out.append(" }")
            return out
        if base.kind != "reg" or base.size != 4:
            raise Unsupported(m + "-op")
        r = "cpu->" + REG32[base.reg]
        if m == "bt":
            return ["{ uint32_t b_ = (%s) & 31u; cpu->cf = (%s >> b_) & 1u; }"
                    % (bit, r)]
        if m == "bts":
            return ["{ uint32_t b_ = (%s) & 31u; cpu->cf = (%s >> b_) & 1u; "
                    "%s |= (1u << b_); }" % (bit, r, r)]
        if m == "btr":
            return ["{ uint32_t b_ = (%s) & 31u; cpu->cf = (%s >> b_) & 1u; "
                    "%s &= ~(1u << b_); }" % (bit, r, r)]
        return ["{ uint32_t b_ = (%s) & 31u; cpu->cf = (%s >> b_) & 1u; "
                "%s ^= (1u << b_); }" % (bit, r, r)]

    def _double_shift(self, m, insn, ops):
        d = self.op(insn, ops[0])
        if d.kind != "reg" or d.size != 4:
            raise Unsupported("shld-mem")
        src = self.rd(self.op(insn, ops[1]), 4)
        cnt = self.rd(self.op(insn, ops[2]), 1)
        # ---- audit A05 (bit 8): SHLD/SHRD flag authorship --------------------
        # ISA (Intel SDM SHLD/SHRD): the count is masked to 5 bits, and a masked
        # count of 0 changes NEITHER the destination NOR the flags.  Otherwise
        # CF = the last bit shifted out, SF/ZF/PF come from the result, AF is
        # undefined, and OF is defined only for count == 1 as
        # MSB(destination) XOR MSB(result).
        # The old emission wrote no flags at all, so every conditional that
        # consumed flags after a SHLD/SHRD used whatever the previous
        # instruction left behind (73 SHLD + 7 SHRD sites in this game).
        # With SREC_AUDIT_OLD bit 8 set the old flag-less form is emitted.
        if m == "shld":
            shift = "v_ = (v0_ << c_) | (s_ >> (32 - c_));"
            cf = "cpu->cf = (v0_ >> (32 - c_)) & 1;"
        else:
            shift = "v_ = (v0_ >> c_) | (s_ << (32 - c_));"
            cf = "cpu->cf = (v0_ >> (c_ - 1)) & 1;"
        return ["{ uint32_t v0_ = %s, s_ = %s, c_ = (%s) & 31;"
                % (self.rd(d, 4), src, cnt),
                "  uint32_t v_ = v0_;",
                "  if (c_) {",
                "    " + shift,
                "    if (!SREC_AUDIT_OLD(8)) {",
                "      SREC_FLAGS_LOGIC(cpu, v_, 32);   /* ZF/SF/PF; CF=OF=AF=0 */",
                "      " + cf,
                "      if (c_ == 1) cpu->of = ((v0_ >> 31) ^ (v_ >> 31)) & 1;",
                "    }",
                "  }",
                "  " + self.wr(d, "v_", 4), " }"]

    def _misc_int(self, m, insn, ops):
        if m in CMOV:
            d = self.op(insn, ops[0])
            if d.kind != "reg" or d.size != 4:
                raise Unsupported("cmov-mem")
            s = self.op(insn, ops[1])
            return ["if (%s) %s" % (CMOV[m], self.wr(d, self.rd(s, 4), 4))]
        if m == "bswap":
            d = self.op(insn, ops[0])
            if d.kind != "reg":
                raise Unsupported("bswap-mem")
            r = "cpu->" + REG32[d.reg]
            return ["%s = ((%s & 0xFFu) << 24) | ((%s & 0xFF00u) << 8) | "
                    "((%s >> 8) & 0xFF00u) | ((%s >> 24) & 0xFFu);"
                    % (r, r, r, r, r)]
        if m in ("bsf", "bsr"):
            d = self.op(insn, ops[0])
            if d.kind != "reg":
                raise Unsupported("bsf-mem")
            s = self.op(insn, ops[1])
            fn = "srec_bsr" if m == "bsr" else "srec_bsf"
            return ["{ uint32_t src_ = %s; cpu->zf = (src_ == 0); "
                    "if (src_) %s }" % (self.rd(s, 4), self.wr(d, "%s(src_)" % fn, 4))]
        raise Unsupported(m)

    def _seg_push(self, m, insn, ops):
        """push/pop/mov of a segment register.

        Selectors carry no meaning for this guest (everything is flat 32-bit),
        but the stack effect of push/pop must be preserved exactly.  `mov ds, mem`
        and friends are pure no-ops.
        """
        head = m.split(" ")[0]
        seg = m.split(" ")[-1]
        sel = {"es": 0x2B, "cs": 0x23, "ss": 0x2B, "ds": 0x2B, "fs": 0x53,
               "gs": 0x6B}.get(seg)
        if sel is None:
            raise Unsupported("seg-" + seg)
        if head == "push":
            return ["PUSH32(cpu, 0x%xu);  /* seg-push %s */" % (sel, seg)]
        if head == "pop":
            return ["{ uint32_t v_ = (uint32_t)POP32(cpu); (void)v_; }  /* seg-pop %s */"
                    % seg]
        return []  # mov to/from a segment register: no architectural effect

    def _bcd(self, m, insn, ops):
        """ASCII/BCD adjust, enter/retf -- rare, but cheap to model exactly."""
        if m == "daa":
            return ["{ uint32_t al_ = cpu->eax & 0xFFu; uint32_t cf_ = cpu->cf;",
                    "  if ((al_ & 0x0F) > 9 || cpu->af) { al_ += 6; cpu->af = 1; }",
                    "  else cpu->af = 0;",
                    "  if (al_ > 0x9F || cf_) { al_ += 0x60; cf_ = 1; }",
                    "  else cf_ = 0;",
                    "  cpu->eax = (cpu->eax & 0xFFFFFF00u) | (al_ & 0xFFu);",
                    "  cpu->cf = cf_; cpu->zf = ((al_ & 0xFFu) == 0); cpu->sf = (al_ >> 7) & 1; }"]
        if m == "das":
            return ["{ uint32_t al_ = cpu->eax & 0xFFu; uint32_t cf_ = cpu->cf;",
                    "  if ((al_ & 0x0F) > 9 || cpu->af) { al_ -= 6; cpu->af = 1; }",
                    "  else cpu->af = 0;",
                    "  if (al_ > 0x9F || cf_) { al_ -= 0x60; cf_ = 1; }",
                    "  else cf_ = 0;",
                    "  cpu->eax = (cpu->eax & 0xFFFFFF00u) | (al_ & 0xFFu);",
                    "  cpu->cf = cf_; cpu->zf = ((al_ & 0xFFu) == 0); cpu->sf = (al_ >> 7) & 1; }"]
        if m == "aaa":
            return ["{ uint32_t al_ = cpu->eax & 0xFFu;",
                    "  if ((al_ & 0x0F) > 9 || cpu->af) { al_ += 6; cpu->eax += 0x100; cpu->af = 1; }",
                    "  else cpu->af = 0;",
                    "  al_ &= 0x0F; cpu->eax = (cpu->eax & 0xFFFFFF00u) | al_;",
                    "  cpu->cf = cpu->af; }"]
        if m == "aas":
            return ["{ uint32_t al_ = cpu->eax & 0xFFu;",
                    "  if ((al_ & 0x0F) > 9 || cpu->af) { al_ -= 6; cpu->eax -= 0x100; cpu->af = 1; }",
                    "  else cpu->af = 0;",
                    "  al_ &= 0x0F; cpu->eax = (cpu->eax & 0xFFFFFF00u) | al_;",
                    "  cpu->cf = cpu->af; }"]
        if m in ("aam", "aad"):
            base = ops[0].imm if ops else 10
            if base == 0:
                base = 10
            return ["{ uint32_t al_ = cpu->eax & 0xFFu, ah_ = 0;",
                    "  if (%d) { ah_ = al_ / %du; al_ = al_ %% %du; }" % (1 if m == "aam" else 0,
                                                                       base, base),
                    "  cpu->eax = (cpu->eax & 0xFFFF0000u) | ((ah_ & 0xFFu) << 8) | (al_ & 0xFFu);",
                    "  cpu->zf = (al_ == 0); cpu->sf = (al_ >> 7) & 1; }"]
        if m == "salc":
            return ["cpu->eax = (cpu->eax & 0xFFFFFF00u) | (cpu->cf ? 0xFFu : 0u);"]
        if m == "enter":
            frame = ops[0].imm if ops else 0
            return ["PUSH32(cpu, cpu->ebp);",
                    "cpu->ebp = (uint32_t)(cpu->esp - 4);",
                    "cpu->esp -= %du;" % (frame & 0xFFFF)]
        if m in ("retf", "lret"):
            n = ops[0].imm if ops else 0
            return ["{ uint32_t ra_ = (uint32_t)POP32(cpu); (void)POP32(cpu);"
                    + (" cpu->esp += %du;" % n if n else "")
                    + " cpu->pc = ra_; SREC_JUMP(cpu); }"]
        raise Unsupported(m)

    def _locked_rmw(self, m, insn, ops):
        """lock inc/dec/add/or/sub/and/xor/xadd: single-threaded guest, so the
        atomic prefix only means "read, modify, write back in one step"."""
        inner = m.split(" ", 1)[1]
        if inner not in ("inc", "dec", "add", "or", "sub", "and", "xor", "xadd"):
            raise Unsupported(m)
        if inner in ("inc", "dec"):
            return self.alu1(inner, insn, ops)
        return self.alu(inner, insn, ops)

    def _rare(self, m, insn, ops):
        if m in NOOP_OPS:
            return []
        if m in TRAP_OPS:
            raise Unsupported(m)
        if m == "arpl":
            return []  # selector privilege levels are meaningless here
        if m == "cpuid":
            return ["srec_cpuid(cpu);"]
        if m == "rdtsc":
            return ["srec_rdtsc(cpu);"]
        if m == "xlatb":
            return ["cpu->eax = (cpu->eax & 0xFFFFFF00u) | "
                    "(uint32_t)(uint8_t)LD8(cpu, cpu->ebx + (cpu->eax & 0xFFu));"]
        if m in ("loop", "loope", "loopne"):
            t = ops[0].imm - self.pe.image_base
            cond = {"loop": "cpu->ecx != 0",
                    "loope": "cpu->ecx != 0 && cpu->zf",
                    "loopne": "cpu->ecx != 0 && !cpu->zf"}[m]
            # not taken: fall through to the next instruction inline
            return ["cpu->ecx--;",
                    "if (%s) { cpu->pc = 0x%xu; SREC_JUMP(cpu); }"
                    % (cond, self.A(t))]
        raise Unsupported(m)

    # --------------------------------------------------------------- strings
    def str_op(self, m, insn, ops):
        rep = False
        core = m
        for pref in ("repne ", "repe ", "rep "):
            if core.startswith(pref):
                rep = True
                core = core[len(pref):]
        if core.endswith(("d", "sd")):
            size = 4
        elif core.endswith(("w", "sw")):
            size = 2
        else:
            size = 1
        width_mask = (1 << (8 * size)) - 1
        delta = "(%d * (cpu->df ? -1 : 1))" % size
        if core.startswith("movs"):
            body = ["{ uint32_t v_ = srec_ldsize(cpu, cpu->esi, %d);" % size,
                    "  srec_stsize(cpu, cpu->edi, v_, %d);" % size,
                    "  cpu->esi = (uint32_t)(cpu->esi + %s);" % delta,
                    "  cpu->edi = (uint32_t)(cpu->edi + %s); }" % delta]
        elif core.startswith("stos"):
            body = ["{ uint32_t v_ = (uint32_t)(cpu->eax & %du);" % width_mask,
                    "  srec_stsize(cpu, cpu->edi, v_, %d);" % size,
                    "  cpu->edi = (uint32_t)(cpu->edi + %s); }" % delta]
        elif core.startswith("lods"):
            body = ["{ uint32_t v_ = srec_ldsize(cpu, cpu->esi, %d);" % size,
                    "  cpu->eax = (uint32_t)((cpu->eax & ~%du) | v_);" % width_mask,
                    "  cpu->esi = (uint32_t)(cpu->esi + %s); }" % delta]
        elif core.startswith("scas"):
            body = ["{ uint32_t a_ = (uint32_t)(cpu->eax & %du);" % width_mask,
                    "  uint32_t b_ = srec_ldsize(cpu, cpu->edi, %d);" % size,
                    "  SREC_FLAGS_SUB(cpu, a_, b_, (uint32_t)((a_ - b_) & %du), %d);"
                    % (width_mask, 8 * size),
                    "  cpu->edi = (uint32_t)(cpu->edi + %s); }" % delta]
        elif core.startswith("cmps"):
            body = ["{ uint32_t a_ = srec_ldsize(cpu, cpu->esi, %d);" % size,
                    "  uint32_t b_ = srec_ldsize(cpu, cpu->edi, %d);" % size,
                    "  SREC_FLAGS_SUB(cpu, a_, b_, (uint32_t)((a_ - b_) & %du), %d);"
                    % (width_mask, 8 * size),
                    "  cpu->esi = (uint32_t)(cpu->esi + %s);" % delta,
                    "  cpu->edi = (uint32_t)(cpu->edi + %s); }" % delta]
        else:
            raise Unsupported(m)
        if not rep:
            return body
        if core.startswith("scas") or core.startswith("cmps"):
            # REP/REPE/REPNE on SCAS/CMPS: x86 compares unconditionally on every
            # step while ECX != 0 and uses ZF only to decide whether to repeat
            # *after* a step; ECX is decremented once per step and that decrement
            # does not modify the flags.  A plain `while (ecx && zf)` that tests the
            # ZF left over from the *previous* instruction is wrong twice over:
            # it can skip the first comparison entirely (when the incoming flags
            # happen to match) and it never decrements ECX.  That broke
            # strncmp() (MSystem 0x100E7E20: `repne scasb` for the NUL,
            # `repe cmpsb` for the body), which made CParser::ParseCommand reject
            # every command node whose syntax string is longer than the word read
            # ("initcampaign" vs "initcampaign<i_expr>") - see
            # docs/evidence/parser_position.md.
            keep = "!cpu->zf" if m.startswith("repne") else "cpu->zf"
            lines = ["if (cpu->ecx != 0) {", "  do {"]
            lines += ["    " + b for b in body]
            lines += ["    cpu->ecx--;",
                      "  } while (cpu->ecx != 0 && %s);" % keep,
                      "}"]
            return lines
        lines = ["while (cpu->ecx != 0) {"]
        lines += ["  " + b for b in body]
        lines += ["  cpu->ecx--;", "}"]
        return lines
    # ------------------------------------------------------------ mul/div
    def _muldiv(self, m, insn, ops):
        """mul/div/idiv/imul with one operand (EDX:EAX = EAX op src)."""
        src_op = ops[0]
        src = self.rd(self.op(insn, src_op), 4)
        if m == "mul":
            return ["{ uint64_t p_ = (uint64_t)cpu->eax * (uint64_t)(%s);" % src,
                    "  cpu->eax = (uint32_t)p_; cpu->edx = (uint32_t)(p_ >> 32);",
                    "  cpu->cf = cpu->of = (cpu->edx != 0); }"]
        if m == "imul":
            return ["{ int64_t p_ = (int64_t)(int32_t)cpu->eax * (int64_t)(int32_t)(%s);"
                    % src,
                    "  cpu->eax = (uint32_t)p_; cpu->edx = (uint32_t)((uint64_t)p_ >> 32);",
                    "  cpu->cf = cpu->of = (cpu->edx != ((uint32_t)p_ >> 31)); }"]
        if m == "div":
            # ---- audit A07 (bit 10): DIV fault model -----------------------
            # ISA (Intel SDM DIV): #DE when the divisor is 0 AND when the
            # quotient does not fit in the destination (EDX >= divisor, i.e.
            # quotient > 0xFFFFFFFF).  The old code trapped only on a zero
            # divisor and silently truncated an overflowing quotient, i.e.
            # corrupted EAX/EDX instead of faulting.
            img = self.pe.image_base + insn.address
            trap = "SREC_TRAP(cpu, 0x%xu);" % img
            log_zero = ('srec_logf("#DE: divide by zero at %x\\n", '
                        '(unsigned)cpu->pc);')
            log_ovf = ('srec_logf("#DE: divide quotient overflow at %x\\n", '
                       '(unsigned)cpu->pc);')
            return ["{ uint64_t n_ = ((uint64_t)cpu->edx << 32) | cpu->eax;",
                    "  uint32_t d_ = (uint32_t)(%s);" % src,
                    "  if (!d_) { " + log_zero + " " + trap + " }",
                    "  else if (!SREC_AUDIT_OLD(10)) {",
                    "    uint64_t q_ = n_ / d_;",
                    "    if (q_ > 0xFFFFFFFFu) { " + log_ovf + " " + trap + " }",
                    "    else { cpu->eax = (uint32_t)q_;",
                    "           cpu->edx = (uint32_t)(n_ - q_ * (uint64_t)d_); } }",
                    "  else { cpu->eax = (uint32_t)(n_ / d_);",
                    "         cpu->edx = (uint32_t)(n_ % d_); } }"]
        # idiv
        # ---- audit A07 (bit 10): IDIV fault model --------------------------
        # ISA (Intel SDM IDIV): #DE on a zero divisor and on any quotient that
        # does not fit in 32 bits.  INT_MIN / -1 is that case with the extra
        # twist that the division itself is undefined behaviour in C: the x86-64
        # host raises SIGFPE, arm64 returns INT_MIN, so the old code behaved
        # differently per host and never reported the fault.  Guard it before
        # the division.
        img = self.pe.image_base + insn.address
        trap = "SREC_TRAP(cpu, 0x%xu);" % img
        log_zero = ('srec_logf("#DE: divide by zero at %x\\n", '
                    '(unsigned)cpu->pc);')
        log_ovf = ('srec_logf("#DE: idiv quotient overflow at %x\\n", '
                   '(unsigned)cpu->pc);')
        return ["{ int64_t n_ = (int64_t)(((uint64_t)cpu->edx << 32) | cpu->eax);",
                "  int32_t d_ = (int32_t)(%s);" % src,
                "  if (!d_) { " + log_zero + " " + trap + " }",
                "  else if (!SREC_AUDIT_OLD(10)) {",
                "    if (n_ == (-9223372036854775807LL - 1LL) && d_ == -1) {",
                "      " + log_ovf + " " + trap,
                "    } else {",
                "      int64_t q_ = n_ / d_;",
                "      if (q_ != (int64_t)(int32_t)q_) { " + log_ovf + " " + trap + " }",
                "      else { cpu->eax = (uint32_t)(int32_t)q_;",
                "             cpu->edx = (uint32_t)(int32_t)(n_ - q_ * (int64_t)d_); }",
                "    } }",
                "  else { cpu->eax = (uint32_t)(int32_t)(n_ / d_);",
                "         cpu->edx = (uint32_t)(int32_t)(n_ % d_); } }"]
