"""x87 / MMX / 3DNow / SSE translation for the Enclave recompiler.

Split out of srec.py so the scalar integer translator stays readable.  Every
method returns a list of C statement strings operating on `cpu` and `cpu->fpu`
(see runtime/fpu.h).  Anything not implemented raises Unsupported so the
coverage report shows it rather than silently emitting wrong code.
"""
import capstone
from capstone import x86 as X

from x86_common import Unsupported, REG32, g  # noqa: F401

XMM_BASE = X.X86_REG_XMM0
MM_BASE = X.X86_REG_MM0
ST_BASE = X.X86_REG_ST0

# arithmetic opcode ids shared with runtime/fpu.h
FADD, FSUB, FMUL, FDIV, FMIN, FMAX = 0, 1, 2, 3, 4, 5
# 3DNow opcode ids shared with runtime/fpu_sse.c
PF_ADD, PF_SUB, PF_MUL, PF_SUBR, PF_ACC, PF_RCP, PF_RCPIT1, PF_RCPIT2, \
    PF_RSQRT, PF_MAX, PF_MIN = range(11)


def xmm_index(reg):
    """xmm0..7, plus the MMX registers mm0..7 which alias their low 64 bits."""
    if XMM_BASE <= reg <= XMM_BASE + 7:
        return reg - XMM_BASE
    if MM_BASE <= reg <= MM_BASE + 7:
        return reg - MM_BASE
    raise Unsupported("xmm-reg-%d" % reg)


def mm_index(reg):
    if MM_BASE <= reg <= MM_BASE + 7:
        return reg - MM_BASE
    # MSVC sometimes encodes MMX operands as XMM0..7 in the assembler text;
    # capstone reports the real MMX ids, so anything else is a mistake.
    if XMM_BASE <= reg <= XMM_BASE + 7:
        return reg - XMM_BASE
    raise Unsupported("mm-reg-%d" % reg)


def is_xmm_reg(reg):
    """True when capstone reports an XMM register rather than an MMX one.

    The runtime aliases MMX onto the low 64 bits of the same xmm slot, but the
    architectural write width differs: MOVD/MOVQ to an XMM register zero the
    lanes they do not write, MOVD/MOVQ to an MMX register leave bits above 63
    alone.  Same slot index, different semantics, so the emitter must look at the
    capstone register id (audit A08, bit 11)."""
    return XMM_BASE <= reg <= XMM_BASE + 15


def st_index(insn, op):
    reg = op.reg
    if ST_BASE <= reg <= ST_BASE + 7:
        return reg - ST_BASE
    name = insn.reg_name(reg)
    if name.startswith("st(") and name.endswith(")"):
        return int(name[3:-1])
    raise Unsupported("st-reg-" + str(name))


GPR_REGS = frozenset(range(X.X86_REG_EAX, X.X86_REG_EAX + 8))


def is_gpr(reg):
    """True for eax/ecx/edx/ebx/esp/ebp/esi/edi (capstone ids 35..42)."""
    return reg in GPR_REGS


class FpuTranslator:
    """Mixin: expects self.op / self.rd / self.wr / self.addr from srec.Recompiler."""

    # ------------------------------------------------------------------ x87
    def x87(self, m, insn, ops):
        sre_op = getattr(self, "_st", None)
        if m in ("fld", "fldz", "fld1", "fldpi", "fldl2e", "fldln2", "fldlg2",
                 "fldl2t", "fild"):
            if not ops:
                const = {"fldz": "0.0L", "fld1": "1.0L",
                         "fldpi": "3.14159265358979323846264338327950288L",
                         "fldl2e": "1.44269504088896340735992468100189214L",
                         "fldln2": "0.693147180559945309417232121458176568L",
                         "fldlg2": "0.301029995663981195213738894724493027L",
                         "fldl2t": "3.32192809488736234787031942948939018L"}[m]
                return ["X87_PUSH(cpu, %s);" % const]
            o = ops[0]
            if o.type == X.X86_OP_REG:
                n = st_index(insn, o)
                return ["X87_PUSH(cpu, X87_ST(%d));" % n]
            x = self.op(insn, o)
            if x.kind == "mem":
                a = self.addr(x.mem)
                if m == "fild":
                    if x.size == 2:
                        return ["X87_PUSH(cpu, x87_ld_i16((int16_t)LD16(cpu, %s)));" % a]
                    if x.size == 4:
                        return ["X87_PUSH(cpu, x87_ld_i32((int32_t)LD32(cpu, %s)));" % a]
                    if x.size == 8:
                        return ["X87_PUSH(cpu, x87_ld_i64((int64_t)LD64(cpu, %s)));" % a]
                else:
                    if x.size == 4:
                        return ["X87_PUSH(cpu, x87_ld_f32((uint32_t)LD32(cpu, %s)));" % a]
                    if x.size == 8:
                        return ["X87_PUSH(cpu, x87_ld_f64((uint64_t)LD64(cpu, %s)));" % a]
                    if x.size == 10:
                        return ["X87_PUSH(cpu, x87_ld_f80(cpu, (uint32_t)(%s)));" % a]
            raise Unsupported("%s-%s%d" % (m, x.kind, x.size))
        if m in ("fst", "fstp", "fist", "fistp", "fisttp"):
            o = ops[0]
            pop = m.endswith("p") or m == "fisttp"
            if o.type == X.X86_OP_REG:
                n = st_index(insn, o)
                if pop:
                    # read the value before the stack pointer moves: with
                    # `X87_ST(n) = X87_POP(cpu)` the order is unspecified and
                    # clang pops first, landing the value in the wrong slot
                    return ["{ x87_t v_ = X87_ST(0); X87_ST(%d) = v_; "
                            "(void)X87_POP(cpu); }" % n]
                return ["X87_ST(%d) = X87_ST(0);" % n]
            x = self.op(insn, o)
            if x.kind != "mem":
                raise Unsupported("%s-%s" % (m, x.kind))
            a = self.addr(x.mem)
            out = []
            if m.startswith("fist"):
                if x.size == 2:
                    out.append("ST16(cpu, %s, (uint16_t)x87_st_i32(X87_ST(0)));" % a)
                elif x.size == 4:
                    out.append("ST32(cpu, %s, (uint32_t)x87_st_i32(X87_ST(0)));" % a)
                elif x.size == 8:
                    out.append("ST64(cpu, %s, (uint64_t)x87_st_i64(X87_ST(0)));" % a)
                else:
                    raise Unsupported("fist-size%d" % x.size)
            else:
                if x.size == 4:
                    out.append("ST32(cpu, %s, x87_st_f32(X87_ST(0)));" % a)
                elif x.size == 8:
                    out.append("ST64(cpu, %s, x87_st_f64(X87_ST(0)));" % a)
                elif x.size == 10:
                    out.append("x87_st_f80(cpu, (uint32_t)(%s), X87_ST(0));" % a)
                else:
                    raise Unsupported("fst-size%d" % x.size)
            if pop:
                out.append("(void)X87_POP(cpu);")
            return out
        if m in ("fadd", "faddp", "fsub", "fsubp", "fsubr", "fsubrp",
                 "fmul", "fmulp", "fdiv", "fdivp", "fdivr", "fdivrp",
                 "fiadd", "fisub", "fisubr", "fimul", "fidiv", "fidivr"):
            return self._x87_arith(m, insn, ops)
        if m in ("fcom", "fcomp", "fcompp", "fucom", "fucomp", "fucompp",
                 "ftst", "ficom", "ficomp"):
            return self._x87_compare(m, insn, ops)
        # capstone spells FCOMIP/FUCOMIP as "fcompi"/"fucompi", and those two
        # are part of the group (they set ZF/PF/CF and *then* pop ST(0)).
        if m in ("fcomi", "fucomi", "fcomip", "fucomip", "fcompi", "fucompi"):
            return self._x87_compare_eflags(m, insn, ops)
        if m == "fxch":
            # capstone lists ['st(0)', 'st(i)']: the partner is operands[1]
            n = st_index(insn, ops[1]) if len(ops) > 1 else 1
            return ["{ x87_t t_ = X87_ST(0); X87_ST(0) = X87_ST(%d); X87_ST(%d) = t_; }"
                    % (n, n)]
        if m in ("fnstsw", "fstsw"):
            if ops and ops[0].type == X.X86_OP_REG:
                if ops[0].reg != X.X86_REG_AX:
                    raise Unsupported("fstsw-reg")
                return ["X87_FSTSW(cpu);"]
            x = self.op(insn, ops[0])
            if x.kind != "mem":
                raise Unsupported("fstsw-operand")
            return ["{ uint16_t sw_; x87_fstsw16(&cpu->fpu, &sw_); ST16(cpu, %s, sw_); }"
                    % self.addr(x.mem)]
        if m == "fnstcw" or m == "fstcw":
            x = self.op(insn, ops[0])
            return ["ST16(cpu, %s, cpu->fpu.fcw);" % self.addr(x.mem)]
        if m == "fldcw":
            x = self.op(insn, ops[0])
            return ["cpu->fpu.fcw = (uint16_t)LD16(cpu, %s);" % self.addr(x.mem)]
        if m in ("fnclex", "fclex"):
            return ["cpu->fpu.fstat &= (uint16_t)~0x7Fu;"]
        if m in ("fninit", "finit"):
            return ["x87_init(&cpu->fpu);"]
        if m == "fchs":
            return ["X87_ST(0) = -X87_ST(0);"]
        if m == "fabs":
            return ["X87_ST(0) = X87_ST(0) < 0 ? -X87_ST(0) : X87_ST(0);"]
        if m == "fsqrt":
            return ["X87_ST(0) = x87_sqrt(X87_ST(0));"]
        if m == "fsin":
            return ["X87_ST(0) = x87_sin(X87_ST(0));"]
        if m == "fcos":
            return ["X87_ST(0) = x87_cos(X87_ST(0));"]
        if m == "fsincos":
            return ["{ x87_t v_ = X87_ST(0); X87_PUSH(cpu, x87_cos(v_)); "
                    "X87_ST(1) = x87_sin(v_); }"]
        if m == "fptan":
            # FPTAN: ST(0) := tan(ST(0)), then push 1.0 (the 387+ form clears C2).
            # Six real sites (binkw32 0x3000D008, enclave 0x46A188, msystem
            # 0x10047724/0x10047AE4) used to end in a TRAP; tan = sin/cos with the
            # same host math the other transcendentals use.
            return ["{ x87_t v_ = X87_ST(0); x87_setcc(&cpu->fpu, 0, 0, 0); "
                    "X87_ST(0) = x87_sin(v_) / x87_cos(v_); "
                    "X87_PUSH(cpu, 1.0); }"]
        if m == "fpatan":
            # FPATAN: ST(1) := atan2(ST(1), ST(0)), then POP.  ST(1) is the
            # *y* argument and ST(0) the *x* argument, so the value that
            # survives the pop (old ST(1)) is y.  The previous emission popped
            # ST(0) first and passed it as y, which computed atan2(x, y) - the
            # angle mirrored about 45 degrees (69 sites, e.g. 0x300014E5).
            return ["{ x87_t x_ = X87_POP(cpu), y_ = X87_ST(0); "
                    "X87_ST(0) = x87_atan2(y_, x_); }"]
        if m == "fyl2x":
            return ["{ x87_t x_ = X87_POP(cpu), y_ = X87_ST(0); "
                    "X87_ST(0) = y_ * x87_log2(x_); }"]
        if m == "fyl2xp1":
            return ["{ x87_t x_ = X87_POP(cpu), y_ = X87_ST(0); "
                    "X87_ST(0) = y_ * x87_log2(x_ + 1.0); }"]
        if m == "f2xm1":
            return ["X87_ST(0) = x87_exp2(X87_ST(0)) - 1.0;"]
        if m == "fscale":
            return ["{ x87_t n_ = X87_ST(1); int e_ = (int)n_; x87_t s_ = 1.0; "
                    "int k_ = e_ < 0 ? -e_ : e_; x87_t b_ = e_ < 0 ? 0.5 : 2.0; "
                    "while (k_) { if (k_ & 1) s_ *= b_; b_ *= b_; k_ >>= 1; } "
                    "X87_ST(0) *= s_; }"]
        if m in ("fprem", "fprem1"):
            return ["{ x87_t r_ = x87_fprem(X87_ST(0), X87_ST(1)); "
                    "x87_setcc(&cpu->fpu, 0, 0, (r_ != X87_ST(0))); X87_ST(0) = r_; }"]
        if m == "frndint":
            return ["{ x87_t v_ = X87_ST(0); X87_ST(0) = (x87_t)(int64_t)v_; }"]
        if m == "fxam":
            # FXAM writes a four-bit classification of st(0) into C3/C2/C0
            # and its sign into C1.  CRT math dispatchers (MXR's fmod among
            # them) jump through a table selected by that classification, so
            # clearing the bits sends normal operands to the wrong handler.
            return ["x87_fxam(&cpu->fpu);"]
        if m == "ffree":
            return []  # register content becomes undefined; stack depth unchanged
        if m == "ffreep":
            # FFREEP st(i): like FFREE but also pops the register stack.
            return ["(void)X87_POP(cpu);"]  # content undefined, depth decreases
        if m in ("fcmovb", "fcmove", "fcmovbe", "fcmovu", "fcmovnb", "fcmovne",
                 "fcmovnbe", "fcmovnu"):
            return self._x87_fcmov(m, insn, ops)
        if m in ("fnstenv", "fstenv", "fnsave", "fsave", "frstor", "fldenv"):
            raise Unsupported(m)
        if m == "fxsave" or m == "fxrstor":
            raise Unsupported(m)
        raise Unsupported(m)

    # ------------------------------------------------------- x87 arithmetic
    #
    # ISA rules for the six arithmetic opcodes (Intel SDM Vol.1 8.3.2 and the
    # FADD/FSUB/FMUL/FDIV pages).  Which register is the destination depends on
    # the *encoding*, and capstone's op_str follows the encoding:
    #
    #   D8 /0,/4,/5 + DC /0,/4,/5  memory operand, one printed operand:
    #       ST(0) is the accumulator, the memory value is the source.
    #       FSUBR/FDIVR are the reversed forms (mem op ST(0)).
    #   D8 C0+i .. D8 FF+i         `op st(i)`, one printed operand:
    #       ST(0) := ST(0) op ST(i)   (reversed forms: ST(i) op ST(0)).
    #   DC C0+i .. DC FF+i         `op st(i), st(0)`, two printed operands:
    #       ST(i) := ST(i) op ST(0)   (reversed forms: ST(0) op ST(i)).
    #   DE C0+i .. DE FF+i         `opp st(i)`, one printed operand:
    #       ST(i) := ST(i) op ST(0), then POP  (reversed forms likewise).
    #
    # The three DE/DC facts that the original code got wrong:
    #   * in the DE group the single printed operand is the *destination*
    #     ST(i), not the source, and the second source is ST(0);
    #   * the result must be written to ST(i) *before* the pop, because the pop
    #     rotates that physical slot to ST(0).  Writing `X87_ST(0) = r_` after
    #     the pop is only equivalent for i == 1 - for `faddp st(2)` it wrote the
    #     slot of old ST(1);
    #   * FSUBRP/FDIVRP need the reversed operand order just like FSUBR/FDIVR.
    #     Without it FSUBP was emitted as `ST(0) - ST(1)`, i.e. the negated
    #     fractional part, and FDIVP as the reciprocal.
    #
    # Why this matters and is not theoretical: MCCDyn's float->int conversion
    # helper 0x12019D30 derives its truncation correction from `fsubp st(1)`
    # (= x - round(x), which must be negative only when the rounding went up).
    # The negated value made SetCompress see frac = -0.5 for x = 12.5, so it
    # decremented the integer and returned 11 instead of 12 for log2(4096),
    # throwing "Window size must be a power of 2." and aborting every
    # MODELS/*.XMD load (docs/evidence/level_render.md, 2026-11-30).
    def _x87_arith(self, m, insn, ops):
        base = m
        pop = False
        if base.endswith("p"):
            base, pop = base[:-1], True
        # 3DNow/MMX forms never reach here; fi* operate on integers in memory
        if base.startswith("fi"):
            x = self.op(insn, ops[-1])
            if x.kind != "mem":
                raise Unsupported(m + "-reg")
            a = self.addr(x.mem)
            ld = {2: "x87_ld_i16((int16_t)LD16(cpu, %s))" % a,
                  4: "x87_ld_i32((int32_t)LD32(cpu, %s))" % a,
                  8: "x87_ld_i64((int64_t)LD64(cpu, %s))" % a}.get(x.size)
            if ld is None:
                raise Unsupported("%s-mem%d" % (m, x.size))
            code = {"fiadd": "+", "fisub": "-", "fisubr": "-", "fimul": "*",
                    "fidiv": "/", "fidivr": "/"}[base]
            if base in ("fisubr", "fidivr"):
                return ["X87_ST(0) = %s - X87_ST(0);" % ld]
            return ["X87_ST(0) = X87_ST(0) %s %s;" % (code, ld)]
        code = {"fadd": "+", "fsub": "-", "fsubr": "-", "fmul": "*",
                "fdiv": "/", "fdivr": "/"}[base]
        reverse = base in ("fsubr", "fdivr")
        mem_src = None
        dst_i, src_n = 0, 0
        if not ops:
            # `faddp`/`fmulp`/... with no operands: ST(1) := ST(1) op ST(0), pop
            dst_i, src_n = 1, 0
        elif len(ops) == 1 and ops[0].type == X.X86_OP_MEM:
            x = self.op(insn, ops[0])
            if x.kind != "mem":
                raise Unsupported("%s-one-op" % m)
            a = self.addr(x.mem)
            if x.size == 4:
                mem_src = "x87_ld_f32((uint32_t)LD32(cpu, %s))" % a
            elif x.size == 8:
                mem_src = "x87_ld_f64((uint64_t)LD64(cpu, %s))" % a
            else:
                raise Unsupported("%s-mem%d" % (m, x.size))
        elif len(ops) == 1 and ops[0].type == X.X86_OP_REG:
            n = st_index(insn, ops[0])
            if pop:
                dst_i, src_n = n, 0       # DE form: operand is ST(i), source ST(0)
            else:
                dst_i, src_n = 0, n       # D8 form: ST(0) is the destination
        elif len(ops) == 2 and ops[0].type == X.X86_OP_REG \
                and ops[1].type == X.X86_OP_REG:
            dst_i = st_index(insn, ops[0])
            src_n = st_index(insn, ops[1])   # DC form: explicit dst, src
        else:
            raise Unsupported("%s-ops" % m)
        lhs = "X87_ST(%d)" % dst_i
        rhs = mem_src if mem_src is not None else "X87_ST(%d)" % src_n
        expr = ("%s %s %s" % (rhs, code, lhs)) if reverse else \
               ("%s %s %s" % (lhs, code, rhs))
        if pop:
            return ["{ x87_t r_ = %s; %s = r_; (void)X87_POP(cpu); }"
                    % (expr, lhs)]
        return ["%s = %s;" % (lhs, expr)]

    # ---------------------------------------------------------- x87 compare
    def _x87_compare(self, m, insn, ops):
        pop_twice = (m == "fcompp" or m == "fucompp")
        pop_one = m in ("fcomp", "fucomp", "ficomp", "fcompp")
        if m in ("ftst",):
            return ["x87_compare(&cpu->fpu, X87_ST(0), 0.0, 0);"]
        if not ops:
            a, b = "X87_ST(0)", "X87_ST(1)"
        else:
            o = ops[0]
            if o.type == X.X86_OP_REG:
                a, b = "X87_ST(0)", "X87_ST(%d)" % st_index(insn, o)
            else:
                x = self.op(insn, o)
                a = "X87_ST(0)"
                if m.startswith("fi"):
                    b = {2: "x87_ld_i16((int16_t)LD16(cpu, %s))",
                         4: "x87_ld_i32((int32_t)LD32(cpu, %s))"}.get(
                             x.size, "x87_ld_i32((int32_t)LD32(cpu, %s))")
                elif x.size == 4:
                    b = "x87_ld_f32((uint32_t)LD32(cpu, %s))"
                elif x.size == 8:
                    b = "x87_ld_f64((uint64_t)LD64(cpu, %s))"
                else:
                    raise Unsupported("%s-mem%d" % (m, x.size))
                b = b % self.addr(x.mem)
        out = ["x87_compare(&cpu->fpu, %s, %s, %d);" % (a, b, 1 if pop_twice else 0)]
        if pop_one and not pop_twice:
            out.append("(void)X87_POP(cpu);")
        return out

    def _x87_compare_eflags(self, m, insn, ops):
        a = "X87_ST(0)"
        b = "X87_ST(%d)" % st_index(insn, ops[0]) if ops else "X87_ST(1)"
        out = ["{ uint32_t f_ = x87_compare_eflags(&cpu->fpu, %s, %s); "
               "cpu->zf = (f_ >> 0) & 1; cpu->pf = (f_ >> 1) & 1; "
               "cpu->cf = (f_ >> 2) & 1; }" % (a, b)]
        # FCOMIP/FUCOMIP pop ST(0) after setting the flags; FCOMI/FUCOMI do not.
        if m in ("fcomip", "fucomip", "fcompi", "fucompi"):
            out.append("(void)X87_POP(cpu);")
        return out

    def _x87_fcmov(self, m, insn, ops):
        cond = {"fcmovb": "CC_B", "fcmove": "CC_E", "fcmovbe": "CC_BE",
                "fcmovu": "CC_P", "fcmovnb": "!CC_B", "fcmovne": "!CC_E",
                "fcmovnbe": "!CC_BE", "fcmovnu": "!CC_P"}[m]
        n = st_index(insn, ops[0])
        return ["if (%s) X87_ST(0) = X87_ST(%d);" % (cond, n)]

    # ------------------------------------------------------ MMX/3DNow/SSE
    def sse(self, m, insn, ops):
        # MMX state tagging is not modelled: nothing to flush
        if m in ("emms", "femms"):
            return []
        # ---- moves -------------------------------------------------------
        if m in ("movq", "movd"):
            return self._sse_mov(insn, ops, 8 if m == "movq" else 4)
        if m in ("movaps", "movups", "movapd", "movupd"):
            return self._sse_mov128(insn, ops, unaligned=True)
        if m in ("movss", "movsd", "addss", "addsd", "mulss", "mulsd",
                 "subss", "subsd", "divss", "divsd", "minss", "maxss",
                 "sqrtss", "sqrtsd"):
            return self._sse_scalar(m, insn, ops)
        if m in ("addps", "subps", "mulps", "divps", "minps", "maxps",
                 "addpd", "subpd", "mulpd", "divpd"):
            return self._sse_packed(m, insn, ops)
        if m in ("andps", "andnps", "orps", "xorps", "andpd", "andnpd",
                 "orpd", "xorpd", "pand", "pandn", "por", "pxor"):
            return self._sse_logic(m, insn, ops)
        if m == "shufps":
            return self._sse_shuf(insn, ops)
        if m in ("punpckhdq", "punpckldq", "punpckhwd", "punpcklwd",
                 "punpckhbw", "punpcklbw"):
            # punpck{l,h}<size>: 'dq' = 4 bytes, 'wd' = 2, 'bw' = 1
            size = {"dq": 4, "wd": 2, "bw": 1}[m[-2:]]
            return self._sse_unpack(insn, ops, size, "h" in m[6:7])
        if m.startswith("padd") or m.startswith("psub"):
            size = {"b": 1, "w": 2, "d": 4, "q": 8}[m[4]]
            add = m.startswith("padd")
            return self._sse_int_pair(insn, ops, size, add)
        if m in ("pslld", "psrld", "psrad", "psllq", "psrlq", "psraw",
                 "psllw", "psrlw"):
            return self._sse_shift(m, insn, ops)
        if m in ("packssdw", "packsswb", "packuswb"):
            mode = {"packssdw": 0, "packsswb": 1, "packuswb": 2}[m]
            return self._sse_pack(insn, ops, mode)
        if m == "pmaddwd":
            return self._sse_pair(insn, ops,
                                  "sse_pmaddwd(&cpu->fpu, %s, %s);")
        if m in ("pfmul", "pfadd", "pfsub", "pfsubr", "pfacc", "pfrcp",
                 "pfrcpit1", "pfrcpit2", "pfrsqrt", "pfrsqit1", "pfmax",
                 "pfmin", "pfcmpeq", "pfcmpge", "pfcmpgt", "pfnacc",
                 "pfpnacc"):
            return self._sse_3dnow(m, insn, ops)
        if m in ("emms", "femms"):
            return []  # x87/MMX tag state is not modelled; nothing to do
        if m in ("comiss", "ucomiss", "comisd", "ucomisd"):
            a = xmm_index(ops[0].reg)
            return self._sse_cmp_flags(insn, ops, a, m.endswith("sd"))
        if m in ("cmpss", "cmpsd", "cmpps", "cmppd") or m.startswith("cmp") and \
                m.endswith(("ps", "ss", "pd", "sd")):
            return self._sse_cmp_pred(m, insn, ops)
        if m in ("cvtss2sd", "cvtsd2ss", "cvtsi2ss", "cvtsi2sd", "cvtss2si",
                 "cvttss2si", "cvtsd2si", "cvttsd2si", "cvtps2pd", "cvtpd2ps",
                 "cvtdq2ps", "cvttps2dq", "cvtdq2pd", "cvtpd2dq", "cvttpd2dq"):
            return self._sse_cvt(m, insn, ops)
        if m in ("pshufd", "pshuflw", "pshufhw", "pshufw"):
            return self._sse_pshuf(insn, ops)
        if m in ("unpcklps", "unpckhps", "unpcklpd", "unpckhpd"):
            return self._sse_unpack_f(m, insn, ops)
        if m in ("movhlps", "movlhps"):
            return self._sse_movhl(m, insn, ops)
        if m in ("movhps", "movlps", "movhpd", "movlpd"):
            return self._sse_movhalf(m, insn, ops)
        if m in ("movmskps", "pmovmskb"):
            return self._sse_movmsk(m, insn, ops)
        if m == "pextrw":
            return self._sse_pextrw(insn, ops)
        if m == "pinsrw":
            return self._sse_pinsrw(insn, ops)
        if m in ("stmxcsr", "ldmxcsr"):
            return self._sse_mxcsr(m, insn, ops)
        if m in ("rsqrtss", "rcpss", "rsqrtps", "rcpps", "sqrtps", "sqrtpd"):
            return self._sse_approx(m, insn, ops)
        if m in ("maskmovq", "maskmovdqu"):
            raise Unsupported(m)
        raise Unsupported(m)

    # ------------------------------------------------------- SSE internals
    def _memaddr(self, insn, o):
        x = self.op(insn, o)
        if x.kind != "mem":
            raise Unsupported("expected-memory")
        return self.addr(x.mem)

    def _sse_mov(self, insn, ops, size):
        d, s = ops[0], ops[1]
        # movd moves 32 bits between a GPR and an MMX/XMM register
        if size == 4 and (is_gpr(d.reg) != is_gpr(s.reg)):
            if is_gpr(d.reg):  # mm -> r32
                dst = self.op(insn, d)
                if dst.kind != "reg":
                    raise Unsupported("movd-dst")
                return [self.wr(dst, "(uint32_t)mmx_get64(&cpu->fpu, %d)"
                                % mm_index(s.reg), 4)]
            src = self.op(insn, s)  # r32 -> mm/xmm
            if src.kind != "reg":
                raise Unsupported("movd-src")
            idx = mm_index(d.reg)
            # audit A08 (bit 11): MOVD to an XMM register zeroes bits 127:32;
            # to an MMX register it zeroes bits 63:32, which the 64-bit store
            # already does.
            if is_xmm_reg(d.reg):
                return ["{ uint32_t v_ = (uint32_t)(%s);" % self.rd(src, 4),
                        "  if (!SREC_AUDIT_OLD(11)) xmm_set32_zero(&cpu->fpu, %d, v_);"
                        % idx,
                        "  else mmx_set64(&cpu->fpu, %d, (uint64_t)v_); }" % idx]
            return ["mmx_set64(&cpu->fpu, %d, (uint64_t)(%s));"
                    % (idx, self.rd(src, 4))]
        if d.type == X.X86_OP_REG and s.type == X.X86_OP_REG:
            dst = mm_index(d.reg)
            src = mm_index(s.reg)
            # audit A08 (bit 11): MOVQ xmm, xmm zeroes bits 127:64 (MOVQ mm, mm
            # keeps the MMX register's 64 bits as they are).
            if size == 8 and is_xmm_reg(d.reg):
                return ["if (!SREC_AUDIT_OLD(11)) "
                        "xmm_set64_zero(&cpu->fpu, %d, mmx_get64(&cpu->fpu, %d));"
                        " else mmx_set64(&cpu->fpu, %d, mmx_get64(&cpu->fpu, %d));"
                        % (dst, src, dst, src)]
            return ["mmx_set64(&cpu->fpu, %d, mmx_get64(&cpu->fpu, %d));" % (dst, src)]
        if d.type == X.X86_OP_REG:
            dst = mm_index(d.reg)
            a = self._memaddr(insn, s)
            xmm = is_xmm_reg(d.reg)
            if size == 8:
                # audit A08 (bit 11): MOVQ xmm, m64 zeroes bits 127:64.
                if xmm:
                    return ["{ uint64_t v_ = LD64(cpu, %s);" % a,
                            "  if (!SREC_AUDIT_OLD(11)) xmm_set64_zero(&cpu->fpu, %d, v_);"
                            % dst,
                            "  else mmx_set64(&cpu->fpu, %d, v_); }" % dst]
                return ["mmx_load64(&cpu->fpu, %d, &cpu->mem[%s]);" % (dst, a)]
            if xmm:
                # audit A08 (bit 11): MOVD xmm, m32 zeroes bits 127:32.
                return ["{ uint32_t v_ = (uint32_t)LD32(cpu, %s);" % a,
                        "  if (!SREC_AUDIT_OLD(11)) xmm_set32_zero(&cpu->fpu, %d, v_);"
                        % dst,
                        "  else mmx_set64(&cpu->fpu, %d, v_); }" % dst]
            return ["{ uint32_t v_ = (uint32_t)LD32(cpu, %s); "
                    "mmx_set64(&cpu->fpu, %d, v_); }" % (a, dst)]
        if s.type == X.X86_OP_REG:
            src = mm_index(s.reg)
            a = self._memaddr(insn, d)
            if size == 8:
                return ["mmx_store64(&cpu->fpu, %d, &cpu->mem[%s]);" % (src, a)]
            return ["{ uint64_t v_ = mmx_get64(&cpu->fpu, %d); "
                    "ST32(cpu, %s, (uint32_t)v_); }" % (src, a)]
        raise Unsupported("movq-mem-mem")

    def _sse_mov128(self, insn, ops, unaligned=False):
        d, s = ops[0], ops[1]
        if d.type == X.X86_OP_REG and s.type == X.X86_OP_REG:
            return ["xmm_load128(&cpu->fpu, %d, &cpu->fpu.xmm[%d][0]);"
                    % (xmm_index(d.reg), xmm_index(s.reg))]
        if d.type == X.X86_OP_REG:
            return ["xmm_load128(&cpu->fpu, %d, &cpu->mem[%s]);"
                    % (xmm_index(d.reg), self._memaddr(insn, s))]
        if s.type == X.X86_OP_REG:
            return ["xmm_store128(&cpu->fpu, %d, &cpu->mem[%s]);"
                    % (xmm_index(s.reg), self._memaddr(insn, d))]
        raise Unsupported("movaps-mem-mem")

    def _sse_scalar(self, m, insn, ops):
        base = {"movss": "mov", "movsd": "mov"}.get(m)
        if base == "mov":
            is_d = m.endswith("sd")
            lanes, width = (2, 8) if is_d else (4, 4)
            # movss/movsd with a memory operand only moves the low element
            d, s = ops[0], ops[1]
            if d.type == X.X86_OP_REG and s.type == X.X86_OP_REG:
                dst, src = xmm_index(d.reg), xmm_index(s.reg)
                if is_d:
                    return ["{ double v_ = 0; xmm_get_f64(&cpu->fpu, %d, &v_); "
                            "xmm_put_f64(&cpu->fpu, %d, v_); }" % (src, dst)]
                return ["{ float v_ = 0; xmm_get_f32(&cpu->fpu, %d, &v_); "
                        "xmm_put_f32(&cpu->fpu, %d, v_); }" % (src, dst)]
            if d.type == X.X86_OP_REG:
                a = self._memaddr(insn, s)
                # audit A08 (bit 11): a MOVSS/MOVSD *load from memory* zeroes
                # the lanes above the one element it writes (Intel SDM:
                # MOVSS xmm, m32 -> 127:32 = 0, MOVSD xmm, m64 -> 127:64 = 0);
                # the register-to-register form above keeps them.
                if is_d:
                    return ["{ double v_ = 0; memcpy(&v_, &cpu->mem[%s], 8); "
                            "if (!SREC_AUDIT_OLD(11)) "
                            "xmm_put_f64_zero(&cpu->fpu, %d, v_); "
                            "else xmm_put_f64(&cpu->fpu, %d, v_); }"
                            % (a, xmm_index(d.reg), xmm_index(d.reg))]
                return ["{ float v_ = 0; memcpy(&v_, &cpu->mem[%s], 4); "
                        "if (!SREC_AUDIT_OLD(11)) "
                        "xmm_put_f32_zero(&cpu->fpu, %d, v_); "
                        "else xmm_put_f32(&cpu->fpu, %d, v_); }"
                        % (a, xmm_index(d.reg), xmm_index(d.reg))]
            if s.type == X.X86_OP_REG:
                a = self._memaddr(insn, d)
                if is_d:
                    return ["{ double v_ = 0; xmm_get_f64(&cpu->fpu, %d, &v_); "
                            "memcpy(&cpu->mem[%s], &v_, 8); }"
                            % (xmm_index(s.reg), a)]
                return ["{ float v_ = 0; xmm_get_f32(&cpu->fpu, %d, &v_); "
                        "memcpy(&cpu->mem[%s], &v_, 4); }"
                        % (xmm_index(s.reg), a)]
            raise Unsupported(m)
        # arithmetic
        code = {"add": FADD, "sub": FSUB, "mul": FMUL, "div": FDIV,
                "min": FMIN, "max": FMAX}.get(m[:3])
        if code is None:
            raise Unsupported(m)
        is_d = m.endswith("sd")
        d = ops[0].reg
        dst = xmm_index(d)
        if ops[1].type == X.X86_OP_REG:
            src = xmm_index(ops[1].reg)
            fn = "sse_arith_f64" if is_d else "sse_arith_f32"
            return ["%s(&cpu->fpu, %d, %d, %d, 1);" % (fn, code, dst, src)]
        a = self._memaddr(insn, ops[1])
        return ["{ xmm_load_tmp(&cpu->fpu, &cpu->mem[%s], %d); "
                "%s(&cpu->fpu, %d, %d, 8, 1); }"
                % (a, 8 if is_d else 4, "sse_arith_f64" if is_d else "sse_arith_f32",
                   code, dst)]

    def _sse_packed(self, m, insn, ops):
        code = {"add": FADD, "sub": FSUB, "mul": FMUL, "div": FDIV,
                "min": FMIN, "max": FMAX}[m[:3]]
        is_d = m.endswith("pd")
        lanes = 2 if is_d else 4
        fn = "sse_arith_f64" if is_d else "sse_arith_f32"
        dst = xmm_index(ops[0].reg)
        if ops[1].type == X.X86_OP_REG:
            src = xmm_index(ops[1].reg)
            return ["%s(&cpu->fpu, %d, %d, %d, %d);" % (fn, code, dst, src, lanes)]
        a = self._memaddr(insn, ops[1])
        return ["{ xmm_load_tmp(&cpu->fpu, &cpu->mem[%s], %d); "
                "%s(&cpu->fpu, %d, %d, 8, %d); }" % (a, lanes * (8 if is_d else 4),
                                                    fn, code, dst, lanes)]

    def _sse_logic(self, m, insn, ops):
        mode = 0
        if m in ("andps", "andpd", "pand"):
            mode = 0
        elif m in ("andnps", "andnpd", "pandn"):
            mode = 1
        elif m in ("orps", "orpd", "por"):
            mode = 2
        else:
            mode = 3
        dst = xmm_index(ops[0].reg)
        if ops[1].type == X.X86_OP_REG:
            src = xmm_index(ops[1].reg)
            return ["sse_pand(&cpu->fpu, %d, %d, %d);" % (dst, src, mode)]
        a = self._memaddr(insn, ops[1])
        return ["{ xmm_load_tmp(&cpu->fpu, &cpu->mem[%s], 16); "
                "sse_pand(&cpu->fpu, %d, 8, %d); }" % (a, dst, mode)]

    def _sse_shuf(self, insn, ops):
        if len(ops) != 3:
            raise Unsupported("shufps-ops")
        dst = xmm_index(ops[0].reg)
        src = xmm_index(ops[1].reg)
        imm = ops[2].imm & 0xFF
        return ["sse_shufps(&cpu->fpu, %d, %d, 0x%x);" % (dst, src, imm)]

    def _sse_unpack(self, insn, ops, size, high):
        dst = xmm_index(ops[0].reg)
        if ops[1].type == X.X86_OP_REG:
            src = xmm_index(ops[1].reg)
            return ["sse_punpck(&cpu->fpu, %d, %d, %d, %d);"
                    % (dst, src, size, 1 if high else 0)]
        a = self._memaddr(insn, ops[1])
        return ["{ xmm_load_tmp(&cpu->fpu, &cpu->mem[%s], 8); "
                "sse_punpck(&cpu->fpu, %d, 8, %d, %d); }"
                % (a, dst, size, 1 if high else 0)]

    def _sse_int_pair(self, insn, ops, size, add):
        dst = xmm_index(ops[0].reg)
        fn = "sse_padd" if add else "sse_psub"
        if ops[1].type == X.X86_OP_REG:
            src = xmm_index(ops[1].reg)
            return ["%s(&cpu->fpu, %d, %d, %d);" % (fn, dst, src, size)]
        a = self._memaddr(insn, ops[1])
        return ["{ xmm_load_tmp(&cpu->fpu, &cpu->mem[%s], 8); "
                "%s(&cpu->fpu, %d, 8, %d); }" % (a, fn, dst, size)]

    def _sse_shift(self, m, insn, ops):
        dst = xmm_index(ops[0].reg)
        # pslld/psrld/psrad shift dwords; psllq/psrlq shift qwords;
        # psllw/psrlw/psraw shift words
        if m in ("psllw", "psrlw", "psraw"):
            size = 2
        elif m in ("psllq", "psrlq"):
            size = 8
        else:
            size = 4
        arith = 1 if m == "psrad" or m == "psraw" else 0
        if ops[1].type == X.X86_OP_IMM:
            count = ops[1].imm & 0xFF
            return ["sse_pshift(&cpu->fpu, %d, %d, %d, %d);"
                    % (dst, size, count, arith)]
        if ops[1].type == X.X86_OP_REG:
            # variable shift count comes from MMX register; rare in this code
            raise Unsupported(m + "-var")
        a = self._memaddr(insn, ops[1])
        return ["{ uint64_t c_ = LD64(cpu, %s); sse_pshift(&cpu->fpu, %d, %d, "
                "(int)(c_ & 0xFF), %d); }" % (a, dst, size, arith)]

    def _sse_pack(self, insn, ops, mode):
        dst = xmm_index(ops[0].reg)
        if ops[1].type == X.X86_OP_REG:
            src = xmm_index(ops[1].reg)
            return ["sse_pack(&cpu->fpu, %d, %d, %d);" % (dst, src, mode)]
        a = self._memaddr(insn, ops[1])
        return ["{ xmm_load_tmp(&cpu->fpu, &cpu->mem[%s], 8); "
                "sse_pack(&cpu->fpu, %d, 8, %d); }" % (a, dst, mode)]

    def _sse_pair(self, insn, ops, fmt):
        dst = xmm_index(ops[0].reg)
        if ops[1].type == X.X86_OP_REG:
            return [fmt % (dst, xmm_index(ops[1].reg))]
        a = self._memaddr(insn, ops[1])
        return ["{ xmm_load_tmp(&cpu->fpu, &cpu->mem[%s], 8); %s }"
                % (a, fmt % (dst, 8))]

    def _sse_3dnow(self, m, insn, ops):
        table = {"pfadd": PF_ADD, "pfsub": PF_SUB, "pfmul": PF_MUL,
                 "pfsubr": PF_SUBR, "pfacc": PF_ACC, "pfrcp": PF_RCP,
                 "pfrcpit1": PF_RCPIT1, "pfrcpit2": PF_RCPIT2,
                 "pfrsqrt": PF_RSQRT, "pfrsqit1": PF_RCPIT1,
                 "pfmax": PF_MAX, "pfmin": PF_MIN, "pfcmpeq": PF_MIN,
                 "pfcmpgt": PF_MAX, "pfcmpge": PF_MIN, "pfnacc": PF_SUBR,
                 "pfpnacc": PF_ACC}
        if m not in table:
            raise Unsupported(m)
        dst = mm_index(ops[0].reg)
        if ops[1].type == X.X86_OP_REG:
            src = mm_index(ops[1].reg)
            return ["sse_3dnow(&cpu->fpu, %d, %d, %d);" % (table[m], dst, src)]
        a = self._memaddr(insn, ops[1])
        return ["{ mmx_load_tmp(&cpu->fpu, &cpu->mem[%s]); "
                "sse_3dnow(&cpu->fpu, %d, %d, 8); }" % (a, table[m], dst)]

    def _sse_cmp_flags(self, insn, ops, a, is_d):
        if ops[1].type == X.X86_OP_REG:
            b = xmm_index(ops[1].reg)
        else:
            self._memaddr(insn, ops[1])
            b = -1
            raise Unsupported("comiss-mem")
        return ["{ uint32_t f_ = (uint32_t)sse_comiss(&cpu->fpu, %d, %d, %d); "
                "cpu->zf = (f_ >> 6) & 1; cpu->pf = (f_ >> 2) & 1; "
                "cpu->cf = f_ & 1; cpu->of = 0; cpu->sf = 0; cpu->af = 0; }"
                % (a, b, 1 if is_d else 0)]

    def _sse_cmp_pred(self, m, insn, ops):
        # cmpps/cmppd/cmpss/cmpsd dst, src, imm8
        if len(ops) != 3:
            raise Unsupported(m)
        is_d = m.endswith("pd") or m.endswith("sd")
        scalar = m.endswith("ss") or m.endswith("sd")
        dst = xmm_index(ops[0].reg)
        imm = ops[2].imm & 7
        fn = "sse_cmp_f64" if is_d else "sse_cmp_f32"
        lanes = 1 if scalar else (2 if is_d else 4)
        if ops[1].type == X.X86_OP_REG:
            src = xmm_index(ops[1].reg)
            return ["%s(&cpu->fpu, %d, %d, %d, %d);" % (fn, imm, dst, src, lanes)]
        raise Unsupported(m + "-mem")

    def _sse_cvt(self, m, insn, ops):
        return ["sse_cvt_op(&cpu->fpu, %d, %d, %d);" % (
            {
                "cvtss2sd": 0, "cvtsd2ss": 1, "cvtsi2ss": 2, "cvtsi2sd": 3,
                "cvtss2si": 4, "cvttss2si": 5, "cvtsd2si": 6, "cvttsd2si": 7,
                "cvtps2pd": 8, "cvtpd2ps": 9, "cvtdq2ps": 10, "cvttps2dq": 11,
                "cvtdq2pd": 12, "cvtpd2dq": 13, "cvttpd2dq": 14,
            }[m], xmm_index(ops[0].reg), xmm_index(ops[1].reg))]

    def _sse_pshuf(self, insn, ops):
        if len(ops) < 3:
            raise Unsupported("pshuf-ops")
        dst = xmm_index(ops[0].reg)
        src = xmm_index(ops[1].reg)
        imm = ops[2].imm & 0xFF
        return ["sse_pshufd(&cpu->fpu, %d, %d, 0x%x);" % (dst, src, imm)]

    def _sse_unpack_f(self, m, insn, ops):
        high = "h" in m
        is_d = m.endswith("pd")
        size = 8 if is_d else 4
        dst = xmm_index(ops[0].reg)
        if ops[1].type == X.X86_OP_REG:
            return ["sse_punpck(&cpu->fpu, %d, %d, %d, %d);"
                    % (dst, xmm_index(ops[1].reg), size, 1 if high else 0)]
        raise Unsupported(m + "-mem")

    def _sse_movhl(self, m, insn, ops):
        dst = xmm_index(ops[0].reg)
        src = xmm_index(ops[1].reg)
        if m == "movhlps":
            return ["sse_movhl(&cpu->fpu, %d, %d, 1);" % (dst, src)]
        return ["sse_movhl(&cpu->fpu, %d, %d, 0);" % (dst, src)]

    def _sse_movhalf(self, m, insn, ops):
        half = "h" in m[3]
        is_d = m.endswith("pd")
        width = 8 if is_d else 4
        if ops[0].type == X.X86_OP_REG:
            dst = xmm_index(ops[0].reg)
            a = self._memaddr(insn, ops[1])
            return ["sse_mem_half(&cpu->fpu, %d, &cpu->mem[%s], %d, %d, 0);"
                    % (dst, a, width, 1 if half else 0)]
        src = xmm_index(ops[1].reg)
        a = self._memaddr(insn, ops[0])
        return ["sse_mem_half(&cpu->fpu, %d, &cpu->mem[%s], %d, %d, 1);"
                % (src, a, width, 1 if half else 0)]

    def _sse_movmsk(self, m, insn, ops):
        src = xmm_index(ops[1].reg)
        dst = self.op(insn, ops[0])
        if m == "movmskps":
            return ["%s" % self.wr(dst, "sse_movmskps(&cpu->fpu, %d)" % src, 4)]
        return ["%s" % self.wr(dst, "(uint32_t)sse_pmovmskb(&cpu->fpu, %d)" % src, 4)]

    def _sse_pextrw(self, insn, ops):
        src = mm_index(ops[1].reg)
        dst = self.op(insn, ops[0])
        imm = ops[2].imm & 7
        return [self.wr(dst, "sse_pextrw(&cpu->fpu, %d, %d)" % (src, imm), 4)]

    def _sse_pinsrw(self, insn, ops):
        dst = mm_index(ops[0].reg)
        imm = ops[2].imm & 7
        if ops[1].type == X.X86_OP_REG:
            return ["sse_pinsrw(&cpu->fpu, %d, mmx_get64(&cpu->fpu, %d), %d);"
                    % (dst, mm_index(ops[1].reg), imm)]
        a = self._memaddr(insn, ops[1])
        return ["sse_pinsrw(&cpu->fpu, %d, (uint64_t)LD16(cpu, %s), %d);"
                % (dst, a, imm)]

    def _sse_mxcsr(self, m, insn, ops):
        a = self._memaddr(insn, ops[0])
        if m == "stmxcsr":
            return ["ST32(cpu, %s, 0x1F80u);" % a]
        return []  # control word changes (rounding mode) are not modelled

    def _sse_approx(self, m, insn, ops):
        dst = xmm_index(ops[0].reg)
        if m in ("rsqrtps", "rcpps", "sqrtps", "sqrtpd"):
            if ops[1].type != X.X86_OP_REG:
                raise Unsupported(m + "-mem")
            return ["sse_approx(&cpu->fpu, %d, %d, %d);" % (
                {"rsqrtps": 0, "rcpps": 1, "sqrtps": 2, "sqrtpd": 3}[m],
                dst, xmm_index(ops[1].reg))]
        # scalar forms
        if ops[1].type != X.X86_OP_REG:
            raise Unsupported(m + "-mem")
        return ["sse_approx_scalar(&cpu->fpu, %d, %d, %d);" % (
            0 if m == "rsqrtss" else 1, dst, xmm_index(ops[1].reg))]