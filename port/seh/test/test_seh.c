/* test_seh.c -- host unit test for port/seh.
 *
 * Freestanding x86-64 Windows build (NDK clang --target=x86_64-pc-windows-msvc,
 * linked with ld.lld -m i386pep against kernel32.Lib, no CRT), exactly like
 * port/win32/src/test_win32.c.
 *
 * What it proves
 * --------------
 * The whole exception path is exercised against the *real* runtime pieces:
 *
 *   * a real cpu_t with flat guest memory and a guest TEB,
 *   * the real dispatcher (runtime/srec_core.c: srec_dispatch, srec_is_thunk,
 *     srec_invoke_thunk, checked guest loads/stores),
 *   * the real walker (src/seh.c) and the real Win32 entry points
 *     (src/win_seh_stubs.c, src/msvc_cxx.cpp-exceptions.c).
 *
 * The guest handlers are **raw x86 machine code placed in guest memory**: each
 * one is assembled from explicit byte emissions below (see emit_*), copied into
 * guest memory at a fixed address and registered in the dispatch table
 * (`g_funcs`) that srec_core.c normally gets from func_table.c.  The test links
 * no recompiled Enclave code, so instead of the generated C the dispatch table
 * points those addresses at `exec_stub()`, a decoder for the handful of
 * instructions the stubs use (mov/inc/xor/ret/push/pop/jmp).  That is the same
 * relationship the port has: guest addresses in, C code that performs the
 * instruction semantics, cpu->pc updated, dispatcher loop continues.
 *
 * Everything else (chain walking, EXCEPTION_RECORD/CONTEXT construction,
 * dispositions, RtlUnwind, the C++ throw record, the unhandled filter) is the
 * production code under test.
 *
 * Prints one PASS/FAIL line per check; exit code 0 when everything passed.
 */
#include "win32_internal.h"   /* shim ABI + checked guest memory helpers */
#include "seh.h"
#include "imports_gen.h"      /* srec_fn_entry / srec_thunk_entry types   */

/* ====================================================================== */
/* platform: the only OS services the test needs                          */
/* ====================================================================== */
__declspec(dllimport) void *__stdcall GetStdHandle(unsigned);
__declspec(dllimport) int __stdcall WriteFile(void *, const void *, unsigned,
                                              unsigned *, void *);
__declspec(dllimport) void __stdcall ExitProcess(unsigned);
__declspec(dllimport) int __stdcall QueryPerformanceCounter(long long *);

void srec_os_write(const char *s, size_t n) {
  unsigned w = 0;
  WriteFile(GetStdHandle((unsigned)-11), s, (unsigned)n, &w, 0);
}

static uint8_t g_native_arena[4u * 1024u * 1024u];
static size_t g_native_used;
void *srec_os_alloc(size_t n) {
  size_t n2 = (n + 15u) & ~(size_t)15u;
  if (g_native_used + n2 > sizeof g_native_arena) return 0;
  {
    void *p = g_native_arena + g_native_used;
    g_native_used += n2;
    memset(p, 0, n2);
    return p;
  }
}

uint64_t srec_os_ticks(void) {
  long long t = 0;
  QueryPerformanceCounter(&t);
  return (uint64_t)t;
}

/* srec_core.c also probes the audio layer for COM trampolines */
int win_audio_com_dispatch_probe(uint32_t pc) { (void)pc; return 0; }
int win_audio_com_dispatch(cpu_t *c, uint32_t pc) {
  (void)c; (void)pc; return 0;
}

/* ====================================================================== */
/* guest memory and layout                                                */
/* ====================================================================== */
#define MEM_SIZE    (8u * 1024u * 1024u)
#define TEB_ADDR    0x00003000u    /* fs_base, like the port's TEB_BASE */
#define DATA_ADDR   0x00008000u    /* flags / counters / recorded values */
#define CODE_ADDR   0x00010000u    /* the guest stub code                */
#define STUB_STRIDE 0x100u
#define STUB(i)     (CODE_ADDR + (uint32_t)(i) * STUB_STRIDE)
#define NSTUBS      11u

#define STACK_TOP     0x00100000u
#define RESUME_A_SP   0x000FF000u  /* stack the "catch" stub runs on */
#define RESUME_B_SP   0x000FE000u
#define FRAME0        0x000FD000u  /* guest SEH registration frames  */
#define FRAME1        0x000FD020u
#define FRAME2        0x000FD040u
#define RET_MAGIC     0xDEADBEEFu

static uint8_t g_mem[MEM_SIZE];
static cpu_t g_test_cpu;
static cpu_t *cpu = &g_test_cpu;

/* The optional thunk-ABI C++ throw entry point (src/msvc_cxx.cpp-exceptions.c).
 * Not in win32.h because the shipped modules never import it. */
void win_msvcrt_CxxThrowException(struct cpu *cpu);

/* data slots (dwords) */
enum {
  D_H0 = 0,        /* times handler 0 (search / unwind frame 0) ran */
  D_H1,            /* times handler 1 (accept / unwind frame 1) ran */
  D_H2,            /* times handler 2 ran (must stay 0 in the unwind test) */
  D_HI,            /* times the inspecting handler ran */
  D_FLAG_A,        /* set by the RESUME_A guest stub */
  D_FLAG_B,        /* set by the RESUME_B guest stub */
  D_FLAG_LAND,     /* set by the RtlUnwind target stub */
  D_FLAG_FILTER,   /* set by the unhandled filter stub */
  D_REC_CODE,      /* record.ExceptionCode seen by a handler */
  D_REC_FLAGS,     /* record.ExceptionFlags */
  D_REC_NPARAMS,   /* record.NumberParameters */
  D_REC_P0,        /* record.ExceptionInformation[0] */
  D_REC_P1,
  D_REC_P2,
  D_UNW0_FLAGS,    /* record.ExceptionFlags seen by unwind frame 0 */
  D_UNW1_FLAGS,
  D_FILTER_CODE,   /* exception code the unhandled filter saw */
  D_RESUME_EAX,    /* EAX at the moment the catch stub was entered */
  D_COUNT
};
#define DATA(slot) (DATA_ADDR + 4u * (uint32_t)(slot))

static void dput(int slot, uint32_t v) { memcpy(g_mem + DATA(slot), &v, 4); }
static uint32_t dget(int slot) {
  uint32_t v = 0;
  memcpy(&v, g_mem + DATA(slot), 4);
  return v;
}
static void put_sentinel(uint32_t at) {
  uint32_t s = (uint32_t)SREC_HOST_SENTINEL;
  memcpy(g_mem + at, &s, 4);
}

/* ====================================================================== */
/* reporting (own formatter: the test links no CRT)                       */
/* ====================================================================== */
static int g_checks, g_fail;
static unsigned tsfmt(char *d, unsigned cap, const char *fmt, va_list ap) {
  unsigned o = 0;
  for (const char *p = fmt; *p && o + 2u < cap; p++) {
    if (*p != '%') { d[o++] = *p; continue; }
    p++;
    int zero = 0, width = 0;
    while (*p == '0') { zero = 1; p++; }
    while (*p >= '1' && *p <= '9') { width = width * 10 + (*p++ - '0'); }
    char t[32];
    int k = 0;
    switch (*p) {
      case 's': {
        const char *s = va_arg(ap, const char *);
        while (s && *s && o + 1u < cap) d[o++] = *s++;
        continue;
      }
      case 'c': t[k++] = (char)va_arg(ap, int); break;
      case 'd': {
        int v = va_arg(ap, int);
        unsigned u = v < 0 ? (unsigned)-v : (unsigned)v;
        if (v < 0 && o + 1u < cap) d[o++] = '-';
        do { t[k++] = (char)('0' + (u % 10u)); u /= 10u; } while (u);
        break;
      }
      case 'u': {
        unsigned u = va_arg(ap, unsigned);
        do { t[k++] = (char)('0' + (u % 10u)); u /= 10u; } while (u);
        break;
      }
      case 'x': case 'X': {
        const char *dig = (*p == 'X') ? "0123456789ABCDEF" : "0123456789abcdef";
        unsigned u = va_arg(ap, unsigned);
        do { t[k++] = dig[u & 15u]; u >>= 4; } while (u);
        break;
      }
      case '%': d[o++] = '%'; continue;
      default: d[o++] = '?'; continue;
    }
    while (width > k && o + 1u < cap) { d[o++] = zero ? '0' : ' '; width--; }
    while (k > 0 && o + 1u < cap) d[o++] = t[--k];
  }
  d[o] = 0;
  return o;
}
static void outf(const char *fmt, ...) {
  char buf[512];
  va_list ap;
  va_start(ap, fmt);
  tsfmt(buf, sizeof buf, fmt, ap);
  va_end(ap);
  srec_os_write(buf, strlen(buf));
}
static void check(int cond, const char *name) {
  g_checks++;
  if (cond) outf("PASS %s\n", name);
  else { g_fail++; outf("FAIL %s\n", name); }
}
static void check_eq(uint32_t got, uint32_t want, const char *name) {
  g_checks++;
  if (got == want) outf("PASS %s\n", name);
  else {
    g_fail++;
    outf("FAIL %s (got %x want %x)\n", name, (unsigned)got, (unsigned)want);
  }
}

/* ====================================================================== */
/* a decoder for the x86 subset used by the guest stubs                   */
/* ====================================================================== */
/* The stubs only use: mov r32,imm32 / mov r/m32,imm32 / mov r/m32,r32 /
 * mov r32,r/m32 / xor eax,eax / inc r/m32 / inc/dec eax / mov eax,[abs] /
 * mov [abs],eax / push imm / push reg / pop reg / jmp short / ret / ret imm16
 * / int3 / nop.  Everything else is reported as a fault so the test can never
 * silently pass with an instruction the decoder does not implement. */
static int g_exec_fault;
static const char *g_exec_fault_why;

static uint32_t gpr(cpu_t *c, int i) { return ((uint32_t *)&c->eax)[i]; }
static void gpr_set(cpu_t *c, int i, uint32_t v) {
  ((uint32_t *)&c->eax)[i] = v;
}
static void exec_fault(cpu_t *c, uint32_t pc, const char *why) {
  g_exec_fault++;
  g_exec_fault_why = why;
  srec_logf("test: exec fault at %x: %s\n", (unsigned)pc, why);
  c->halt = 1;
  srec_halt_reason = "test-exec-fault";
}
static int rd8(cpu_t *c, uint32_t a, uint8_t *v) {
  if (a >= c->mem_size) return 0;
  *v = c->mem[a];
  return 1;
}
static int rd32(cpu_t *c, uint32_t a, uint32_t *v) {
  if (a > c->mem_size || 4u > c->mem_size - a) return 0;
  memcpy(v, c->mem + a, 4);
  return 1;
}
static int wr32(cpu_t *c, uint32_t a, uint32_t v) {
  if (a > c->mem_size || 4u > c->mem_size - a) return 0;
  memcpy(c->mem + a, &v, 4);
  return 1;
}
static int push32m(cpu_t *c, uint32_t v) {
  c->esp -= 4u;
  return wr32(c, c->esp, v);
}
static int pop32m(cpu_t *c, uint32_t *v) {
  if (!rd32(c, c->esp, v)) return 0;
  c->esp += 4u;
  return 1;
}

/* Effective address of a memory operand whose ModRM byte is at `pc`.
 * Supports [reg], [reg+disp8], [reg+disp32], [disp32], [esp(+disp)].
 * Returns 0 for anything else (including mod == 3, a register operand). */
static int ea_of(cpu_t *c, uint32_t pc, uint32_t *ea, uint32_t *adv) {
  uint8_t m;
  if (!rd8(c, pc, &m)) return 0;
  uint8_t mod = (uint8_t)(m >> 6), rm = (uint8_t)(m & 7);
  uint32_t n = 1, a = 0;
  int base = -1;
  if (mod == 3) return 0;
  if (rm == 4) {                        /* SIB */
    uint8_t sib;
    if (!rd8(c, pc + 1, &sib)) return 0;
    n = 2;
    if ((sib >> 6) != 0) return 0;       /* scale != 1 unsupported */
    if (((sib >> 3) & 7) != 4) return 0; /* index register unsupported */
    if ((sib & 7) == 5 && mod == 0) base = -1;
    else base = (int)(sib & 7);
  } else if (rm == 5 && mod == 0) {
    base = -1;                           /* [disp32] */
  } else {
    base = (int)rm;
  }
  if (mod == 0) {
    if (base < 0) {
      if (!rd32(c, pc + n, &a)) return 0;
      n += 4;
    } else {
      a = gpr(c, base);
    }
  } else if (mod == 1) {
    uint8_t d;
    if (!rd8(c, pc + n, &d)) return 0;
    n += 1;
    a = (base < 0 ? 0u : gpr(c, base)) + (uint32_t)(int32_t)(int8_t)d;
  } else {
    uint32_t d;
    if (!rd32(c, pc + n, &d)) return 0;
    n += 4;
    a = (base < 0 ? 0u : gpr(c, base)) + d;
  }
  *ea = a;
  *adv = n;
  return 1;
}

/* Execute the guest stub at cpu->pc until it returns (cpu->pc = popped
 * return address) or the guest halts.  This is registered in g_funcs, i.e. it
 * plays the role of one recompiled function. */
static void exec_stub(cpu_t *c) {
  uint32_t pc = c->pc;
  for (unsigned steps = 0; steps < 4096; steps++) {
    uint8_t op;
    if (!rd8(c, pc, &op)) { exec_fault(c, pc, "pc outside guest memory"); return; }
    switch (op) {
      case 0x90: pc += 1; break;                        /* nop */
      case 0xCC:                                        /* int3 */
        c->pc = pc;
        c->halt = 1;
        srec_halt_reason = "test-int3";
        return;
      case 0xC3: {                                      /* ret */
        uint32_t r;
        if (!pop32m(c, &r)) { exec_fault(c, pc, "ret with bad stack"); return; }
        c->pc = r;
        return;
      }
      case 0xC2: {                                      /* ret imm16 */
        uint16_t n;
        uint32_t r;
        if (pc + 3 > c->mem_size) { exec_fault(c, pc, "ret imm"); return; }
        memcpy(&n, c->mem + pc + 1, 2);
        if (!pop32m(c, &r)) { exec_fault(c, pc, "ret imm bad stack"); return; }
        c->esp += n;
        c->pc = r;
        return;
      }
      case 0x33: {                                      /* xor eax,eax */
        uint8_t b;
        if (!rd8(c, pc + 1, &b) || b != 0xC0) {
          exec_fault(c, pc, "unsupported 0x33 form");
          return;
        }
        c->eax = 0;
        pc += 2;
        break;
      }
      case 0x40: c->eax += 1; pc += 1; break;           /* inc eax */
      case 0x48: c->eax -= 1; pc += 1; break;           /* dec eax */
      case 0x68: {                                      /* push imm32 */
        uint32_t v;
        if (!rd32(c, pc + 1, &v) || !push32m(c, v)) {
          exec_fault(c, pc, "push imm32");
          return;
        }
        pc += 5;
        break;
      }
      case 0x6A: {                                      /* push imm8 */
        uint8_t v;
        if (!rd8(c, pc + 1, &v) || !push32m(c, (uint32_t)(int32_t)(int8_t)v)) {
          exec_fault(c, pc, "push imm8");
          return;
        }
        pc += 2;
        break;
      }
      case 0xEB: {                                      /* jmp short */
        uint8_t d;
        if (!rd8(c, pc + 1, &d)) { exec_fault(c, pc, "jmp"); return; }
        pc = pc + 2 + (uint32_t)(int32_t)(int8_t)d;
        break;
      }
      case 0xA1: {                                      /* mov eax,[disp32] */
        uint32_t a, v;
        if (!rd32(c, pc + 1, &a) || !rd32(c, a, &v)) {
          exec_fault(c, pc, "mov eax,[abs]");
          return;
        }
        c->eax = v;
        pc += 5;
        break;
      }
      case 0xA3: {                                      /* mov [disp32],eax */
        uint32_t a;
        if (!rd32(c, pc + 1, &a) || !wr32(c, a, c->eax)) {
          exec_fault(c, pc, "mov [abs],eax");
          return;
        }
        pc += 5;
        break;
      }
      case 0x89:                                        /* mov r/m32,r32 */
      case 0x8B: {                                      /* mov r32,r/m32 */
        uint8_t m;
        if (!rd8(c, pc + 1, &m)) { exec_fault(c, pc, "modrm"); return; }
        int reg = (m >> 3) & 7;
        if ((m >> 6) == 3) {                            /* register direct */
          int rm = m & 7;
          if (op == 0x89) gpr_set(c, rm, gpr(c, reg));
          else gpr_set(c, reg, gpr(c, rm));
          pc += 2;
          break;
        }
        uint32_t ea, adv;
        if (!ea_of(c, pc + 1, &ea, &adv)) {
          exec_fault(c, pc, "unsupported modrm addressing");
          return;
        }
        if (op == 0x89) {
          if (!wr32(c, ea, gpr(c, reg))) { exec_fault(c, pc, "store"); return; }
        } else {
          uint32_t v;
          if (!rd32(c, ea, &v)) { exec_fault(c, pc, "load"); return; }
          gpr_set(c, reg, v);
        }
        pc += 1 + adv;
        break;
      }
      case 0xC7: {                                      /* mov r/m32,imm32 */
        uint8_t m;
        if (!rd8(c, pc + 1, &m)) { exec_fault(c, pc, "modrm"); return; }
        if (((m >> 3) & 7) != 0 || (m >> 6) == 3) {
          exec_fault(c, pc, "unsupported C7 form");
          return;
        }
        uint32_t ea, adv, v;
        if (!ea_of(c, pc + 1, &ea, &adv) || !rd32(c, pc + 1 + adv, &v)) {
          exec_fault(c, pc, "mov imm32");
          return;
        }
        if (!wr32(c, ea, v)) { exec_fault(c, pc, "mov imm32 store"); return; }
        pc += 1 + adv + 4;
        break;
      }
      case 0xFF: {                                      /* inc/dec r/m32 */
        uint8_t m;
        if (!rd8(c, pc + 1, &m)) { exec_fault(c, pc, "modrm"); return; }
        int reg = (m >> 3) & 7;
        if (reg > 1) { exec_fault(c, pc, "unsupported FF /reg"); return; }
        uint32_t ea, adv, v;
        if (!ea_of(c, pc + 1, &ea, &adv) || !rd32(c, ea, &v)) {
          exec_fault(c, pc, "FF operand");
          return;
        }
        if (!wr32(c, ea, reg == 0 ? v + 1u : v - 1u)) {
          exec_fault(c, pc, "FF store");
          return;
        }
        pc += 1 + adv;
        break;
      }
      default:
        if (op >= 0x50 && op <= 0x57) {                  /* push reg */
          if (!push32m(c, gpr(c, op - 0x50))) {
            exec_fault(c, pc, "push reg");
            return;
          }
          pc += 1;
          break;
        }
        if (op >= 0x58 && op <= 0x5F) {                  /* pop reg */
          uint32_t v;
          if (!pop32m(c, &v)) { exec_fault(c, pc, "pop reg"); return; }
          gpr_set(c, op - 0x58, v);
          pc += 1;
          break;
        }
        if (op >= 0xB8 && op <= 0xBF) {                  /* mov reg,imm32 */
          uint32_t v;
          if (!rd32(c, pc + 1, &v)) { exec_fault(c, pc, "mov imm32"); return; }
          gpr_set(c, op - 0xB8, v);
          pc += 5;
          break;
        }
        exec_fault(c, pc, "unsupported opcode");
        return;
    }
  }
  exec_fault(c, pc, "stub did not return in 4096 instructions");
}

/* ---- the dispatch table the generated build would supply ---------------- */
#define STUB_ENTRY(i) { STUB(i), exec_stub }
const srec_fn_entry g_funcs[NSTUBS] = {
  STUB_ENTRY(0), STUB_ENTRY(1), STUB_ENTRY(2), STUB_ENTRY(3), STUB_ENTRY(4),
  STUB_ENTRY(5), STUB_ENTRY(6), STUB_ENTRY(7), STUB_ENTRY(8), STUB_ENTRY(9),
  STUB_ENTRY(10),
};
const unsigned g_func_count = NSTUBS;

/* no import thunks are needed: the shims are invoked directly, exactly the way
 * srec_invoke_thunk would (arguments pushed, return address on top). */
const srec_thunk_entry g_thunks[1] = { { 0, 0 } };
const unsigned g_thunk_count = 0;
const srec_import_table g_import_tables[1] = { { 0, 0, 0 } };
const unsigned g_import_table_count = 0;

/* ====================================================================== */
/* guest stub assembly                                                     */
/* ====================================================================== */
/* Emitters spell out the exact machine code; the comment gives the mnemonic so
 * the stubs below read like the assembly they are. */
static uint8_t g_sbuf[STUB_STRIDE];
static uint32_t g_slen;
static int g_asm_overflow;
static void e_reset(void) { memset(g_sbuf, 0x90, sizeof g_sbuf); g_slen = 0; }
static void e8(uint8_t b) {
  if (g_slen >= sizeof g_sbuf) { g_asm_overflow++; return; }
  g_sbuf[g_slen++] = b;
}
static void e32(uint32_t v) {
  e8((uint8_t)(v & 0xFF));
  e8((uint8_t)((v >> 8) & 0xFF));
  e8((uint8_t)((v >> 16) & 0xFF));
  e8((uint8_t)((v >> 24) & 0xFF));
}
/* C7 05 aa vv   mov dword ptr [aa], vv */
static void e_mov_abs_imm32(uint32_t a, uint32_t v) {
  e8(0xC7); e8(0x05); e32(a); e32(v);
}
/* FF 05 aa      inc dword ptr [aa] */
static void e_inc_abs(uint32_t a) { e8(0xFF); e8(0x05); e32(a); }
/* B8 vv         mov eax, vv */
static void e_mov_eax_imm32(uint32_t v) { e8(0xB8); e32(v); }
/* 33 C0         xor eax, eax */
static void e_xor_eax_eax(void) { e8(0x33); e8(0xC0); }
/* 8B <modrm> [disp]  mov reg, [base(+disp)]   (modrm = mod/reg/rm) */
static void e_mov_reg_base(uint8_t reg, uint8_t base) {
  e8(0x8B); e8((uint8_t)(0x00 | (reg << 3) | base));
}
static void e_mov_reg_base_disp8(uint8_t reg, uint8_t base, uint8_t d) {
  e8(0x8B); e8((uint8_t)(0x40 | (reg << 3) | base)); e8(d);
}
/* 8B 4C 24 d    mov ecx, dword ptr [esp+d] */
static void e_mov_ecx_esp_disp8(uint8_t d) { e8(0x8B); e8(0x4C); e8(0x24); e8(d); }
/* 8B 44 24 d    mov eax, dword ptr [esp+d] */
static void e_mov_eax_esp_disp8(uint8_t d) { e8(0x8B); e8(0x44); e8(0x24); e8(d); }
/* C7 81/89 dd vv  mov dword ptr [ecx+d], vv */
static void e_mov_ecx_ptr_imm32(uint32_t d, uint32_t v) {
  e8(0xC7);
  if (d <= 0x7Fu) { e8(0x41); e8((uint8_t)d); }
  else { e8(0x81); e32(d); }
  e32(v);
}
/* 89 0D aa      mov dword ptr [aa], ecx */
static void e_mov_abs_ecx(uint32_t a) { e8(0x89); e8(0x0D); e32(a); }
/* 8B 09         mov ecx, dword ptr [ecx] */
static void e_mov_ecx_ptr_ecx(void) { e8(0x8B); e8(0x09); }
/* 8B 08         mov ecx, dword ptr [eax] */
static void e_mov_ecx_ptr_eax(void) { e8(0x8B); e8(0x08); }
static void e_ret(void) { e8(0xC3); }

/* Offsets inside the guest i386 CONTEXT (from include/seh.h) */
#define CTX_EAX 0xB0u
#define CTX_EIP 0xB8u
#define CTX_ESP 0xC4u

/* Handler 0: not mine -- bump a counter, return ExceptionContinueSearch. */
static void build_h_search(void) {
  e_reset();
  e_inc_abs(DATA(D_H0));
  e_mov_eax_imm32(SEH_CONTINUE_SEARCH);
  e_ret();
}
/* Handler 1: accept -- bump a counter, rewrite the CONTEXT so the guest
 * resumes at RESUME_A with EAX = 0x1234 and a fresh stack, return
 * ExceptionContinueExecution. */
static void build_h_accept(void) {
  e_reset();
  e_inc_abs(DATA(D_H1));
  e_mov_ecx_esp_disp8(0x0C);                 /* mov ecx,[esp+0Ch] pContext */
  e_mov_ecx_ptr_imm32(CTX_EIP, STUB(3));     /* mov [ecx+0B8h], RESUME_A   */
  e_mov_ecx_ptr_imm32(CTX_ESP, RESUME_A_SP); /* mov [ecx+0C4h], stack      */
  e_mov_ecx_ptr_imm32(CTX_EAX, 0x1234);      /* mov [ecx+0B0h], 1234h      */
  e_xor_eax_eax();                           /* ExceptionContinueExecution */
  e_ret();
}
/* Handler 2: inspect the EXCEPTION_RECORD, then accept and resume at RESUME_B.
 * Used both for the RaiseException payload check and for the C++ throw. */
static void build_h_inspect(void) {
  e_reset();
  e_inc_abs(DATA(D_HI));
  e_mov_eax_esp_disp8(0x04);                 /* mov eax,[esp+4]  pExcept */
  e_mov_ecx_ptr_eax();                       /* mov ecx,[eax]    code    */
  e_mov_abs_ecx(DATA(D_REC_CODE));
  e_mov_eax_esp_disp8(0x04);
  e_mov_reg_base_disp8(1, 0, 0x04);          /* mov ecx,[eax+4]  flags   */
  e_mov_abs_ecx(DATA(D_REC_FLAGS));
  e_mov_eax_esp_disp8(0x04);
  e_mov_reg_base_disp8(1, 0, 0x10);          /* [eax+10h] nparams        */
  e_mov_abs_ecx(DATA(D_REC_NPARAMS));
  e_mov_eax_esp_disp8(0x04);
  e_mov_reg_base_disp8(1, 0, 0x14);          /* ExceptionInformation[0]  */
  e_mov_abs_ecx(DATA(D_REC_P0));
  e_mov_eax_esp_disp8(0x04);
  e_mov_reg_base_disp8(1, 0, 0x18);          /* [1]                      */
  e_mov_abs_ecx(DATA(D_REC_P1));
  e_mov_eax_esp_disp8(0x04);
  e_mov_reg_base_disp8(1, 0, 0x1C);          /* [2]                      */
  e_mov_abs_ecx(DATA(D_REC_P2));
  e_mov_ecx_esp_disp8(0x0C);                 /* pContext                 */
  e_mov_ecx_ptr_imm32(CTX_EIP, STUB(4));     /* resume at RESUME_B       */
  e_mov_ecx_ptr_imm32(CTX_ESP, RESUME_B_SP);
  e_xor_eax_eax();
  e_ret();
}
/* RESUME_A: the guest continuation the accepting handler selected. */
static void build_resume_a(void) {
  e_reset();
  e_mov_abs_imm32(DATA(D_FLAG_A), 1);
  e8(0xA3); e32(DATA(D_RESUME_EAX));         /* mov [abs],eax: catch EAX */
  e_ret();
}
/* RESUME_B: same, different flag (inspect / C++ throw tests). */
static void build_resume_b(void) {
  e_reset();
  e_mov_abs_imm32(DATA(D_FLAG_B), 1);
  e_ret();
}
/* Unwind frame handler: count, record ExceptionFlags, ContinueSearch. */
static void build_unwind(int count_slot, int flags_slot) {
  e_reset();
  e_inc_abs(DATA(count_slot));
  e_mov_eax_esp_disp8(0x04);                 /* pExcept */
  e_mov_reg_base_disp8(1, 0, 0x04);          /* mov ecx,[eax+4] flags */
  e_mov_abs_ecx(DATA(flags_slot));
  e_mov_eax_imm32(SEH_CONTINUE_SEARCH);
  e_ret();
}
/* The RtlUnwind target_ip: the guest resumes here after the unwind. */
static void build_landed(void) {
  e_reset();
  e_mov_abs_imm32(DATA(D_FLAG_LAND), 1);
  e_ret();
}
/* The top-level unhandled-exception filter:
 *   LONG WINAPI filter(EXCEPTION_POINTERS *ep) {
 *     flag = 1;
 *     code = ep->ExceptionRecord->ExceptionCode;   // [[ep]+0]+0
 *     return EXCEPTION_EXECUTE_HANDLER;            // 1
 *   }
 */
static void build_filter(void) {
  e_reset();
  e_mov_abs_imm32(DATA(D_FLAG_FILTER), 1);
  e_mov_eax_esp_disp8(0x04);                 /* mov eax,[esp+4] ep       */
  e_mov_ecx_ptr_eax();                       /* mov ecx,[eax]   record*  */
  e_mov_ecx_ptr_ecx();                       /* mov ecx,[ecx]   code     */
  e_mov_abs_ecx(DATA(D_FILTER_CODE));
  e_mov_eax_imm32(1);                        /* EXCEPTION_EXECUTE_HANDLER */
  e_ret();
}

static void place_stub(int idx) {
  memcpy(g_mem + STUB(idx), g_sbuf, g_slen);
  memset(g_mem + STUB(idx) + g_slen, 0x90, STUB_STRIDE - g_slen);
}

/* ====================================================================== */
/* guest helpers                                                          */
/* ====================================================================== */
/* Build one SEH registration frame: { next, handler, scope }. */
static uint32_t mkframe(uint32_t at, uint32_t next, uint32_t handler) {
  uint32_t f[3];
  f[0] = next;
  f[1] = handler;
  f[2] = 0xFFFFFFFFu;               /* MSVC's "try level -1" slot */
  memcpy(g_mem + at, f, sizeof f);
  return at;
}
static void set_chain(uint32_t head) { memcpy(g_mem + TEB_ADDR, &head, 4); }
static uint32_t get_chain(void) {
  uint32_t v = 0;
  memcpy(&v, g_mem + TEB_ADDR, 4);
  return v;
}

/* Invoke a shim the way srec_invoke_thunk does: push the stdcall arguments in
 * reverse, then the guest return address.  Shims that transfer control never
 * come back here; callers inspect cpu->pc afterwards. */
static void call_shim(void (*fn)(cpu_t *), int nargs, const uint32_t *args) {
  for (int i = nargs - 1; i >= 0; i--) push32m(cpu, args[i]);
  push32m(cpu, RET_MAGIC);
  fn(cpu);
}
/* A shim that returns normally (stdcall): verify esp/pc like test_win32.c. */
static int g_bad_abi;
static uint32_t call_shim_ret(void (*fn)(cpu_t *), int nargs,
                              const uint32_t *args) {
  uint32_t saved = cpu->esp;
  call_shim(fn, nargs, args);
  if (cpu->esp != saved || cpu->pc != RET_MAGIC) g_bad_abi++;
  return cpu->eax;
}

/* Run the dispatcher until it stops, then clear the stop so the next scenario
 * starts from a clean machine. */
static void run_guest(uint32_t entry) {
  cpu->pc = entry;
  cpu->halt = 0;
  srec_dispatch(cpu);
  cpu->halt = 0;
}

/* ====================================================================== */
/* layout checks                                                          */
/* ====================================================================== */
static void test_layout(void) {
  check_eq((uint32_t)sizeof(seh_frame), 12u, "layout: seh_frame is 12 bytes");
  check_eq((uint32_t)offsetof(seh_frame, next), 0u, "layout: frame.next @0");
  check_eq((uint32_t)offsetof(seh_frame, handler), 4u,
           "layout: frame.handler @4");
  check_eq((uint32_t)offsetof(seh_frame, scope), 8u,
           "layout: frame.scope @8 (MSVC CRT slot)");
  check_eq((uint32_t)sizeof(seh_exception_record), 0x50u,
           "layout: EXCEPTION_RECORD is 0x50 bytes");
  check_eq((uint32_t)offsetof(seh_exception_record, code), 0x00u,
           "layout: record.code @0");
  check_eq((uint32_t)offsetof(seh_exception_record, flags), 0x04u,
           "layout: record.flags @4");
  check_eq((uint32_t)offsetof(seh_exception_record, record), 0x08u,
           "layout: record.record @8");
  check_eq((uint32_t)offsetof(seh_exception_record, address), 0x0Cu,
           "layout: record.address @0C");
  check_eq((uint32_t)offsetof(seh_exception_record, nparams), 0x10u,
           "layout: record.nparams @10");
  check_eq((uint32_t)offsetof(seh_exception_record, params), 0x14u,
           "layout: record.params @14");
  check_eq((uint32_t)sizeof(seh_context), 0x2CCu,
           "layout: CONTEXT is 0x2CC bytes (x86)");
  check_eq((uint32_t)offsetof(seh_context, seg_fs), 0x90u,
           "layout: CONTEXT.SegFs @90");
  check_eq((uint32_t)offsetof(seh_context, edi), 0x9Cu,
           "layout: CONTEXT.Edi @9C");
  check_eq((uint32_t)offsetof(seh_context, eax), 0xB0u,
           "layout: CONTEXT.Eax @B0");
  check_eq((uint32_t)offsetof(seh_context, ebp), 0xB4u,
           "layout: CONTEXT.Ebp @B4");
  check_eq((uint32_t)offsetof(seh_context, eip), 0xB8u,
           "layout: CONTEXT.Eip @B8");
  check_eq((uint32_t)offsetof(seh_context, eflags), 0xC0u,
           "layout: CONTEXT.EFlags @C0");
  check_eq((uint32_t)offsetof(seh_context, esp), 0xC4u,
           "layout: CONTEXT.Esp @C4");
  check_eq((uint32_t)offsetof(seh_context, seg_ss), 0xC8u,
           "layout: CONTEXT.SegSs @C8");
  check_eq((uint32_t)offsetof(seh_context, extended), 0xCCu,
           "layout: CONTEXT.ExtendedRegisters @CC");
  check_eq((uint32_t)sizeof(seh_fpu_save), 0x70u,
           "layout: FLOATING_SAVE_AREA is 0x70 bytes");
  check_eq(SEH_CONTEXT_FULL, 0x10007u, "layout: CONTEXT_FULL == 0x10007");
  check_eq((uint32_t)sizeof(seh_exception_pointers), 8u,
           "layout: EXCEPTION_POINTERS is 8 bytes");
}

/* ====================================================================== */
/* context conversion                                                     */
/* ====================================================================== */
static void test_context_roundtrip(void) {
  seh_context ctx;
  cpu_t *c = cpu;
  c->eax = 0x11111111u; c->ebx = 0x22222222u; c->ecx = 0x33333333u;
  c->edx = 0x44444444u; c->esi = 0x55555555u; c->edi = 0x66666666u;
  c->ebp = 0x77777777u; c->esp = 0x000F0000u; c->pc = 0x12345678u;
  c->cf = 1; c->zf = 1; c->df = 1; c->of = 0; c->sf = 1;
  seh_context_from_cpu(c, &ctx);
  check_eq(ctx.context_flags, SEH_CONTEXT_FULL, "context: flags == FULL");
  check_eq(ctx.eip, 0x12345678u, "context: Eip comes from cpu->pc");
  check_eq(ctx.esp, 0x000F0000u, "context: Esp comes from cpu->esp");
  check_eq(ctx.ebp, 0x77777777u, "context: Ebp is copied");
  check_eq(ctx.seg_cs & 0xFFFFu, 0x1Bu, "context: SegCs is 0x1b");
  check_eq(ctx.seg_ss & 0xFFFFu, 0x23u, "context: SegSs is 0x23");
  check_eq(ctx.seg_fs & 0xFFFFu, 0x3Bu, "context: SegFs is 0x3b");
  check_eq((ctx.eflags >> 0) & 1u, 1u, "context: EFLAGS.CF mirrors cpu->cf");
  check_eq((ctx.eflags >> 6) & 1u, 1u, "context: EFLAGS.ZF mirrors cpu->zf");
  {
    cpu_t c2;
    memset(&c2, 0, sizeof c2);
    ctx.eax = 0xAAAAAAAAu; ctx.eip = 0x0BADF00Du; ctx.esp = 0x0FF10000u;
    seh_cpu_from_context(&c2, &ctx);
    check_eq(c2.eax, 0xAAAAAAAAu, "context: apply restores EAX");
    check_eq(c2.pc, 0x0BADF00Du, "context: apply restores Eip -> pc");
    check_eq(c2.esp, 0x0FF10000u, "context: apply restores Esp");
    check_eq(c2.zf, 1u, "context: apply restores EFLAGS.ZF");
  }
}

/* ====================================================================== */
/* scenario 1: dispatcher + decoder sanity                                */
/* ====================================================================== */
static void test_executor_sanity(void) {
  uint32_t got = 0;
  check(g_exec_fault == 0, "exec: no decoder fault so far");
  dput(D_FLAG_A, 0);
  check_eq((uint32_t)seh_call_guest(cpu, STUB(3), 0, (const uint32_t *)0, &got),
           0u, "exec: seh_call_guest runs a guest stub to its ret");
  check_eq(dget(D_FLAG_A), 1u, "exec: the guest stub's store took effect");
  check(g_exec_fault == 0, "exec: the guest stub used only decoded opcodes");
}

/* ====================================================================== */
/* scenario 2: ContinueSearch is skipped, outer handler accepts           */
/* ====================================================================== */
static void test_continue_search(void) {
  uint32_t args[4];
  dput(D_H0, 0); dput(D_H1, 0); dput(D_FLAG_A, 0); dput(D_RESUME_EAX, 0);
  /* chain: FRAME0 (h_search) innermost, FRAME1 (h_accept) outer */
  mkframe(FRAME0, FRAME1, STUB(0));
  mkframe(FRAME1, SEH_CHAIN_END, STUB(1));
  set_chain(FRAME0);
  put_sentinel(RESUME_A_SP);
  args[0] = SEH_STATUS_ACCESS_VIOLATION;
  args[1] = 0;
  args[2] = 0;
  args[3] = 0;
  cpu->esp = STACK_TOP;
  call_shim(win_kernel32_RaiseException, 4, args);
  check_eq(dget(D_H0), 1u, "search: inner handler ran once");
  check_eq(dget(D_H1), 1u, "search: outer handler ran once (skip worked)");
  check_eq(cpu->pc, STUB(3), "search: guest resumed at the rewritten EIP");
  check_eq(cpu->eax, 0x1234u, "search: guest resumed with the rewritten EAX");
  check_eq(cpu->esp, RESUME_A_SP,
           "search: guest resumed on the rewritten stack");
  run_guest(cpu->pc);
  check_eq(dget(D_FLAG_A), 1u,
           "search: the guest stub at the rewritten EIP really executed");
  check_eq(dget(D_RESUME_EAX), 0x1234u,
           "search: the rewritten EAX is what the guest code resumes with");
  check_eq(get_chain(), FRAME0,
           "search: a first-pass dispatch leaves fs:[0] alone");
}

/* ====================================================================== */
/* scenario 3: the record a handler receives                              */
/* ====================================================================== */
static void test_record_contents(void) {
  uint32_t args[4];
  uint32_t payload[3];
  dput(D_HI, 0); dput(D_FLAG_B, 0);
  dput(D_REC_CODE, 0); dput(D_REC_NPARAMS, 0);
  mkframe(FRAME0, SEH_CHAIN_END, STUB(2));
  set_chain(FRAME0);
  put_sentinel(RESUME_B_SP);
  payload[0] = 0xAAAA0001u;
  payload[1] = 0xAAAA0002u;
  payload[2] = 0xAAAA0003u;
  memcpy(g_mem + 0x2000, payload, sizeof payload);
  args[0] = 0x12345678u;            /* code */
  args[1] = SEH_NONCONTINUABLE;     /* flags */
  args[2] = 3;                      /* nargs */
  args[3] = 0x2000u;                /* args VA */
  cpu->esp = STACK_TOP;
  call_shim(win_kernel32_RaiseException, 4, args);
  check_eq(dget(D_HI), 1u, "record: the handler was called");
  check_eq(dget(D_REC_CODE), 0x12345678u,
           "record: ExceptionCode is the RaiseException code");
  check_eq(dget(D_REC_FLAGS), SEH_NONCONTINUABLE,
           "record: ExceptionFlags is the RaiseException flags");
  check_eq(dget(D_REC_NPARAMS), 3u,
           "record: NumberParameters is the RaiseException nargs");
  check_eq(dget(D_REC_P0), 0xAAAA0001u,
           "record: ExceptionInformation[0] copied from guest memory");
  check_eq(dget(D_REC_P1), 0xAAAA0002u,
           "record: ExceptionInformation[1] copied from guest memory");
  check_eq(dget(D_REC_P2), 0xAAAA0003u,
           "record: ExceptionInformation[2] copied from guest memory");
  check_eq(cpu->pc, STUB(4), "record: resumed at the rewritten EIP");
  run_guest(cpu->pc);
  check_eq(dget(D_FLAG_B), 1u, "record: the continuation stub executed");
}

/* ====================================================================== */
/* scenario 4: RtlUnwind                                                  */
/* ====================================================================== */
static void test_rtlunwind(void) {
  uint32_t args[4];
  uint32_t resume_esp;
  dput(D_H0, 0); dput(D_H1, 0); dput(D_H2, 0);
  dput(D_UNW0_FLAGS, 0); dput(D_UNW1_FLAGS, 0); dput(D_FLAG_LAND, 0);
  /* three frames: FRAME0 innermost (h_unwind0), FRAME1 (h_unwind1),
   * FRAME2 outermost (h_unwind2) -- the unwind targets FRAME2, so its own
   * handler must NOT run. */
  mkframe(FRAME0, FRAME1, STUB(5));
  mkframe(FRAME1, FRAME2, STUB(6));
  mkframe(FRAME2, SEH_CHAIN_END, STUB(7));
  set_chain(FRAME0);
  /* The resumption stack: [call_site_esp] must be the sentinel, because
   * RtlUnwind "returns" to target_ip with the stack as if the stdcall had
   * returned (4 arguments popped). */
  cpu->esp = STACK_TOP;
  put_sentinel(STACK_TOP);
  resume_esp = STACK_TOP;
  args[0] = FRAME2;                 /* target frame */
  args[1] = STUB(8);                /* target ip (the LANDED stub) */
  args[2] = 0;                      /* no exception record */
  args[3] = 0xCAFEu;                /* return value -> EAX */
  call_shim(win_kernel32_RtlUnwind, 4, args);
  check_eq(dget(D_H0), 1u, "unwind: innermost frame handler ran");
  check_eq(dget(D_H1), 1u, "unwind: second frame handler ran");
  check_eq(dget(D_H2), 0u, "unwind: target frame handler did NOT run");
  check_eq(dget(D_UNW0_FLAGS) & SEH_UNWINDING, SEH_UNWINDING,
           "unwind: frame 0 saw EXCEPTION_UNWINDING in the record");
  check_eq(dget(D_UNW1_FLAGS) & SEH_UNWINDING, SEH_UNWINDING,
           "unwind: frame 1 saw EXCEPTION_UNWINDING in the record");
  check_eq(cpu->pc, STUB(8), "unwind: control transferred to target_ip");
  check_eq(cpu->eax, 0xCAFEu, "unwind: EAX = RtlUnwind return_value");
  check_eq(cpu->esp, resume_esp,
           "unwind: ESP = call-site stack (stdcall arguments popped)");
  check_eq(get_chain(), FRAME2, "unwind: fs:[0] relinked to the target frame");
  run_guest(cpu->pc);
  check_eq(dget(D_FLAG_LAND), 1u,
           "unwind: the target_ip guest stub executed after the transfer");
}

/* ====================================================================== */
/* scenario 5: unhandled -> top-level filter -> halt                      */
/* ====================================================================== */
static void test_unhandled(void) {
  uint32_t args[4];
  uint32_t fargs[1];
  uint32_t sp0;
  dput(D_H0, 0); dput(D_FLAG_FILTER, 0); dput(D_FILTER_CODE, 0);
  mkframe(FRAME0, SEH_CHAIN_END, STUB(0));     /* always ContinueSearch */
  set_chain(FRAME0);
  seh_set_unhandled_filter(0);
  cpu->esp = STACK_TOP;
  cpu->pc = 0;
  fargs[0] = STUB(9);
  check_eq(call_shim_ret(win_kernel32_SetUnhandledExceptionFilter, 1, fargs),
           0u, "unhandled: SetUnhandledExceptionFilter returns the old filter");
  check_eq(seh_get_unhandled_filter(), STUB(9),
           "unhandled: the filter VA is remembered");
  args[0] = SEH_CXX_EXCEPTION_CODE;
  args[1] = SEH_NONCONTINUABLE;
  args[2] = 0;
  args[3] = 0;
  cpu->esp = STACK_TOP;
  cpu->pc = 0;
  cpu->halt = 0;
  sp0 = STACK_TOP - 4u * 5u;          /* win_sp_: the return-address slot */
  call_shim(win_kernel32_RaiseException, 4, args);
  check_eq(dget(D_H0), 1u, "unhandled: the chain was searched");
  check_eq(dget(D_FLAG_FILTER), 1u,
           "unhandled: the top-level filter was called");
  check_eq(dget(D_FILTER_CODE), SEH_CXX_EXCEPTION_CODE,
           "unhandled: the filter saw the exception code");
  check(cpu->halt != 0, "unhandled: RaiseException halted the guest");
  /* A normal stdcall return would have popped the return address and the four
   * arguments (esp = win_sp_ + 20) and set pc to the return address.  Neither
   * happened: the exception was never resumed at the throw site. */
  check_eq(cpu->esp, sp0,
           "unhandled: the stub kept its return address (no normal return)");
  check(cpu->pc != RET_MAGIC,
        "unhandled: RaiseException did not return to its caller");
  check_eq((uint32_t)strcmp(srec_halt_reason, "unhandled-exception"), 0u,
           "unhandled: the halt reason says unhandled-exception");
  cpu->halt = 0;
  seh_set_unhandled_filter(0);
}

/* ====================================================================== */
/* scenario 6: corrupt chain / non-recompiled handler must be rejected    */
/* ====================================================================== */
static void test_corrupt_chain(void) {
  uint32_t args[4];
  args[0] = SEH_STATUS_ACCESS_VIOLATION; args[1] = 0; args[2] = 0; args[3] = 0;
  dput(D_H0, 0); dput(D_H1, 0);
  /* (a) registration pointer outside guest memory */
  set_chain(0xFFFFFFF0u);
  cpu->esp = STACK_TOP;
  cpu->halt = 0;
  call_shim(win_kernel32_RaiseException, 4, args);
  check(cpu->halt != 0, "corrupt: out-of-range fs:[0] is rejected");
  check_eq((uint32_t)strcmp(srec_halt_reason, "unhandled-exception"), 0u,
           "corrupt: reported as unhandled, not as a guest fault");
  cpu->halt = 0;
  /* (b) frame whose handler is not recompiled code */
  mkframe(FRAME0, SEH_CHAIN_END, 0x00DEAD00u);
  set_chain(FRAME0);
  cpu->esp = STACK_TOP;
  call_shim(win_kernel32_RaiseException, 4, args);
  check(cpu->halt != 0, "corrupt: handler outside g_funcs is rejected");
  cpu->halt = 0;
  /* (c) frame with a null handler */
  mkframe(FRAME0, SEH_CHAIN_END, 0u);
  set_chain(FRAME0);
  cpu->esp = STACK_TOP;
  call_shim(win_kernel32_RaiseException, 4, args);
  check(cpu->halt != 0, "corrupt: null handler is rejected");
  cpu->halt = 0;
  /* (d) a valid frame whose next pointer wraps into unmapped space */
  mkframe(FRAME0, 0x7FFFFFF0u, STUB(0));
  set_chain(FRAME0);
  cpu->esp = STACK_TOP;
  call_shim(win_kernel32_RaiseException, 4, args);
  check_eq(dget(D_H0), 1u, "corrupt: the valid frame still ran");
  check(cpu->halt != 0, "corrupt: the wrapped next pointer stopped the walk");
  cpu->halt = 0;
  check(g_exec_fault == 0, "corrupt: no stub decoder fault was involved");
}

/* ====================================================================== */
/* scenario 7: the MSVC C++ throw contract                                */
/* ====================================================================== */
static void test_cxx_throw(void) {
  uint32_t args[2];
  uint32_t object = 0x00A00000u, throw_info = 0x00B00000u;
  dput(D_HI, 0); dput(D_FLAG_B, 0);
  mkframe(FRAME0, SEH_CHAIN_END, STUB(2));
  set_chain(FRAME0);
  put_sentinel(RESUME_B_SP);
  cpu->esp = STACK_TOP;
  args[0] = object;
  args[1] = throw_info;
  call_shim(win_msvcrt_CxxThrowException, 2, args);
  check_eq(dget(D_HI), 1u, "cxx: a handler saw the throw");
  check_eq(dget(D_REC_CODE), SEH_CXX_EXCEPTION_CODE,
           "cxx: ExceptionCode is 0xE06D7363");
  check_eq(dget(D_REC_FLAGS), SEH_NONCONTINUABLE,
           "cxx: ExceptionFlags is EXCEPTION_NONCONTINUABLE");
  check_eq(dget(D_REC_NPARAMS), 3u, "cxx: NumberParameters is 3");
  check_eq(dget(D_REC_P0), SEH_CXX_MAGIC,
           "cxx: ExceptionInformation[0] is the 0x19930520 signature");
  check_eq(dget(D_REC_P1), object,
           "cxx: ExceptionInformation[1] is the thrown object");
  check_eq(dget(D_REC_P2), throw_info,
           "cxx: ExceptionInformation[2] is the ThrowInfo");
  check_eq(cpu->pc, STUB(4), "cxx: control resumed in the catch block");
  run_guest(cpu->pc);
  check_eq(dget(D_FLAG_B), 1u, "cxx: the catch continuation executed");
}

/* ====================================================================== */
/* setup + entry point                                                    */
/* ====================================================================== */
static void setup(void) {
  memset(g_mem, 0, sizeof g_mem);
  memset(cpu, 0, sizeof *cpu);
  cpu->mem = g_mem;
  cpu->mem_size = MEM_SIZE;
  cpu->fs_base = TEB_ADDR;
  cpu->gs_base = 0;
  cpu->esp = STACK_TOP;
  cpu->ebp = STACK_TOP;
  cpu->fpu.fcw = 0x037F;
  set_chain(SEH_CHAIN_END);

  /* assemble and place every guest stub */
  build_h_search();                          place_stub(0);
  build_h_accept();                          place_stub(1);
  build_h_inspect();                         place_stub(2);
  build_resume_a();                          place_stub(3);
  build_resume_b();                          place_stub(4);
  build_unwind(D_H0, D_UNW0_FLAGS);          place_stub(5);
  build_unwind(D_H1, D_UNW1_FLAGS);          place_stub(6);
  build_unwind(D_H2, D_UNW1_FLAGS);          place_stub(7);
  build_landed();                            place_stub(8);
  build_filter();                            place_stub(9);
  build_resume_b();                          place_stub(10);

  /* sanity: every stub must sit inside g_funcs */
  for (unsigned i = 0; i < NSTUBS; i++)
    if (!seh_is_guest_code(cpu, STUB(i))) g_exec_fault += 1000;

  seh_set_scratch(0, 0);   /* let seh.c pick the default (top 64 KiB) */
  seh_reset();
  seh_trace = 0;
}

static int run_all(void) {
  static const char banner[] = "== enclave SEH unit test ==\n";
  srec_os_write(banner, sizeof banner - 1u);
  setup();
  test_layout();
  test_context_roundtrip();
  test_executor_sanity();
  setup();
  test_continue_search();
  setup();
  test_record_contents();
  setup();
  test_rtlunwind();
  setup();
  test_unhandled();
  setup();
  test_corrupt_chain();
  setup();
  test_cxx_throw();
  check_eq((uint32_t)g_bad_abi, 0u, "abi: returning shims restored esp and pc");
  check_eq((uint32_t)g_exec_fault, 0u, "exec: the decoder never faulted");
  check_eq((uint32_t)g_asm_overflow, 0u,
           "asm: every guest stub fit in its code slot");
  outf("== %d checks, %d failures ==\n", g_checks, g_fail);
  return g_fail == 0 ? 0 : 1;
}

void mainCRTStartup(void) {
  int rc = run_all();
  ExitProcess((unsigned)rc);
  for (;;) { }
}
