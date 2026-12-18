/* Recompilation runtime: CPU state, flat guest memory, flags, x87, SSE/MMX and
 * the native dispatcher.  Freestanding (no CRT) so it links into an APK on
 * Android and into a test binary on Windows-on-ARM / x86-64 alike. */
#ifndef SREC_H
#define SREC_H
#include <stdint.h>
#include <stddef.h>
#include "fpu.h"

typedef struct cpu {
  uint32_t eax, ecx, edx, ebx, esp, ebp, esi, edi; /* GPR 0..7 */
  uint32_t pc;        /* guest address to execute next */
  uint32_t img_base;  /* guest address the recompiled image is mapped at */
  uint32_t gs_base;
  uint32_t fs_base;   /* TEB pointer for fs:[..] accesses */
  uint32_t cf, pf, af, zf, sf, of;
  uint32_t df;   /* direction flag for string ops */
  srec_fpu_t fpu;     /* x87 stack + xmm/mmx registers */
  uint8_t *mem;
  uint32_t mem_size;
  /* perf-agent: mem_size-4 / mem_size-2 (0 when the memory is too small), so
   * the inline guest-memory fast path is `a <= mem_lim4` (one 32-bit compare,
   * no 64-bit add).  Set wherever mem_size is set; a zero value just means
   * every access takes the bounds-checked slow path (load32/store32), so a
   * cpu_t that forgot to set them stays correct. */
  uint32_t mem_lim4;
  uint32_t mem_lim2;
  int halt;
  unsigned tid;       /* guest thread index: per-thread diagnostics live here */
} cpu_t;

/* ---- audit A09: the guest GPR file must stay eight packed uint32_t ----------
 * The guest is 32-bit i386 running on a 64-bit host, and the model deliberately
 * keeps *only* the architectural 32 bits: a `mov r32, ...` or an ALU write is a
 * full store into a uint32_t field, so there is no upper half that could keep a
 * stale value (the x86-64 "32-bit writes zero-extend" rule has nothing to act
 * on here).  Two things depend on that: GPR(c,i) below aliases the eight fields
 * as an array, and generated code relies on `wr()`'s 32-bit assignment being
 * the whole register.  If a field is ever widened, both break silently - hence
 * these compile-time assertions (audit patch A09, translator_audit_patches.md;
 * compile-time only, no SREC_AUDIT_OLD bit, revert = delete this block). */
#if defined(__cplusplus)
static_assert(sizeof(((cpu_t *)0)->eax) == 4, "guest GPR must stay 32-bit");
static_assert(offsetof(cpu_t, ecx) - offsetof(cpu_t, eax) == 4,
              "guest GPR file must stay packed");
static_assert(offsetof(cpu_t, edi) - offsetof(cpu_t, eax) == 28,
              "guest GPR file must stay eight packed uint32_t");
#else
_Static_assert(sizeof(((cpu_t *)0)->eax) == 4, "guest GPR must stay 32-bit");
_Static_assert(offsetof(cpu_t, ecx) - offsetof(cpu_t, eax) == 4,
               "guest GPR file must stay packed");
_Static_assert(offsetof(cpu_t, edi) - offsetof(cpu_t, eax) == 28,
               "guest GPR file must stay eight packed uint32_t");
#endif

extern cpu_t *g_cpu;

/* Guest-thread index of the calling native thread.  It has to be THREAD-local:
 * the import rings and the shadow call stack are indexed by it, and with one
 * shared value each thread's diagnostic slot froze at creation time.  That made
 * the watchdog report threads 0/1 "spinning" in calls that were only their first
 * few milliseconds of work (measured 2026-11-28, see STATUS.md section 3). */
#if defined(_WIN32)
/* The freestanding Windows harness has no CRT TLS runtime and its image carries
 * no usable PE TLS directory (only 4 bytes of .tls): a compiler thread-local
 * variable there is a hard access violation the moment a worker thread touches
 * it - measured 2026-11-28 in win_kernel32_Sleep, host_harness_stall.md.
 * Note clang targeting *-windows-msvc defines _MSC_VER too, so _WIN32 must be
 * tested first.  The host is a diagnostic oracle only, so its counters may be
 * shared; the device, where the per-thread rings matter, has bionic TLS. */
#define SREC_THREAD_LOCAL
#elif defined(_MSC_VER)
#define SREC_THREAD_LOCAL __declspec(thread)
#else
#define SREC_THREAD_LOCAL __thread
#endif
extern SREC_THREAD_LOCAL unsigned srec_current_thread;

/* guest memory access (bounds checked; report a fault and halt) */
/* IMPORTANT: the 8/16-bit readers return the *unsigned* value of the guest
 * memory halfword/byte, exactly like the CPU's memory operand.  Whether the
 * instruction zero- or sign-extends it is the instruction's business, and the
 * translator spells that out: `movzx` assigns LD8()/LD16() directly (so it must
 * be zero-extended) and `movsx` wraps it in `(int32_t)(int8_t)` / `(int16_t)`.
 * These used to return int8_t/int16_t, so EVERY `movzx r32, byte ptr` /
 * `movzx r32, word ptr` in the game sign-extended its operand.  That is what
 * broke the level load: the GUI record writer GameWorld 0x100D68C0 read the
 * record length 0xD1 as 0xFFFFFFD1, so its signed bound check
 * (`cursor+len+2 <= 0xFA`) passed instead of failing, and the following
 * `rep movsd` copied 67 108 864 dwords off the end of guest memory
 * (docs/evidence/level_render.md, "2026-11-30 GUI palette fault"). */
int32_t load32(cpu_t *c, uint32_t a);
uint16_t load16(cpu_t *c, uint32_t a);
uint8_t load8(cpu_t *c, uint32_t a);
void store32(cpu_t *c, uint32_t a, uint32_t v);
void store16(cpu_t *c, uint32_t a, uint16_t v);
void store8(cpu_t *c, uint32_t a, uint8_t v);

enum { OP_F_ADD = 0, OP_F_SUB = 1, OP_F_LOGIC = 2 };
void set_flags_result(cpu_t *c, uint32_t a, uint32_t b, uint32_t r, int bits, int op);
uint32_t shift_op(cpu_t *c, int code, uint32_t v, uint32_t count, int bits);
void sahf_flags(cpu_t *c);
void lahf_flags(cpu_t *c);

/* ---- inline fast paths for the generated code -----------------------------
 * The generated C reaches guest memory only through the LD/ST macros and
 * updates flags through the SREC_FLAGS_* macros defined further down.  Those
 * were an out-of-line call per access/ALU op; once the dispatcher probes were
 * gated, that call overhead (and the bounds check / flag switch behind it)
 * became a large part of the per-instruction cost, especially on the device
 * where the generated units are -O2.  These inline versions are byte-for-byte
 * the same arithmetic as load32/store32/set_flags_result in srec_core.c and
 * fall back to the real function only on a fault (where guest_fault and the
 * reporting live).  `static inline` keeps the host -O0 build working (each TU
 * gets a local copy; behaviour identical). */
#ifndef SREC_NO_INLINE_FAST
static inline int32_t srec_ld32_fast(cpu_t *c, uint32_t a) {
  uint32_t b;
  if (__builtin_expect(a <= c->mem_lim4, 1)) {
    __builtin_memcpy(&b, c->mem + a, 4);
    return (int32_t)b;
  }
  return load32(c, a);
}
static inline uint16_t srec_ld16_fast(cpu_t *c, uint32_t a) {
  uint16_t b;
  if (__builtin_expect(a <= c->mem_lim2, 1)) {
    __builtin_memcpy(&b, c->mem + a, 2);
    return b;
  }
  return load16(c, a);
}
static inline uint8_t srec_ld8_fast(cpu_t *c, uint32_t a) {
  if (__builtin_expect(a < c->mem_size, 1)) return (uint8_t)c->mem[a];
  return load8(c, a);
}
static inline void srec_st32_fast(cpu_t *c, uint32_t a, uint32_t v) {
  if (__builtin_expect(a <= c->mem_lim4, 1)) {
    __builtin_memcpy(c->mem + a, &v, 4);
    return;
  }
  store32(c, a, v);
}
static inline void srec_st16_fast(cpu_t *c, uint32_t a, uint16_t v) {
  if (__builtin_expect(a <= c->mem_lim2, 1)) {
    __builtin_memcpy(c->mem + a, &v, 2);
    return;
  }
  store16(c, a, v);
}
static inline void srec_st8_fast(cpu_t *c, uint32_t a, uint8_t v) {
  if (__builtin_expect(a < c->mem_size, 1)) {
    c->mem[a] = v;
    return;
  }
  store8(c, a, v);
}
static inline uint8_t srec_parity8(uint32_t v) {
  v ^= v >> 4; v ^= v >> 2; v ^= v >> 1;
  return (uint8_t)((v & 1u) ^ 1u);
}
static inline void srec_set_flags_fast(cpu_t *c, uint32_t a, uint32_t b,
                                       uint32_t r, int bits, int op) {
  uint32_t m = bits >= 32 ? 0xFFFFFFFFu : ((1u << bits) - 1u);
  a &= m; b &= m; r &= m;
  switch (op) {
    case OP_F_ADD:
      c->cf = (r < a);
      c->of = (((a ^ r) & (b ^ r)) >> (bits - 1)) & 1u;
      c->af = ((a ^ b ^ r) >> 4) & 1u; break;
    case OP_F_SUB:
      /* CF from the result so chained `sbb`s keep their borrow (same rule as
       * set_flags_result in srec_core.c; see the long comment there). */
      c->cf = (r > a);
      c->of = (((a ^ b) & (a ^ r)) >> (bits - 1)) & 1u;
      c->af = ((a ^ b ^ r) >> 4) & 1u; break;
    default:
      c->cf = 0; c->of = 0; c->af = 0; break;
  }
  c->zf = (r == 0);
  c->sf = (r >> (bits - 1)) & 1u;
  c->pf = srec_parity8(r & 0xFFu);
}
#endif  /* !SREC_NO_INLINE_FAST */

/* the generated code's memory access macros (see the fast paths above) */
#ifdef SREC_NO_INLINE_FAST
#define LD32(c, a) load32((c), (uint32_t)(a))
#define LD16(c, a) load16((c), (uint32_t)(a))
#define LD8(c, a) load8((c), (uint32_t)(a))
#define ST32(c, a, v) store32((c), (uint32_t)(a), (uint32_t)(v))
#define ST16(c, a, v) store16((c), (uint32_t)(a), (uint16_t)(v))
#define ST8(c, a, v) store8((c), (uint32_t)(a), (uint8_t)(v))
#else
#define LD32(c, a) srec_ld32_fast((c), (uint32_t)(a))
#define LD16(c, a) srec_ld16_fast((c), (uint32_t)(a))
#define LD8(c, a) srec_ld8_fast((c), (uint32_t)(a))
#define ST32(c, a, v) srec_st32_fast((c), (uint32_t)(a), (uint32_t)(v))
#define ST16(c, a, v) srec_st16_fast((c), (uint32_t)(a), (uint16_t)(v))
#define ST8(c, a, v) srec_st8_fast((c), (uint32_t)(a), (uint8_t)(v))
#endif

/* bit scans (0 -> 32, caller sets ZF) */
static inline uint32_t srec_bsf(uint32_t v) {
  uint32_t i = 0;
  if (!v) return 0;
  while (!(v & 1u)) { v >>= 1; i++; }
  return i;
}
static inline uint32_t srec_bsr(uint32_t v) {
  uint32_t i = 31;
  if (!v) return 0;
  while (!((v >> i) & 1u)) i--;
  return i;
}

void srec_cpuid(cpu_t *c);
void srec_rdtsc(cpu_t *c);
uint32_t srec_pushf(cpu_t *c);
void srec_popf(cpu_t *c, uint32_t v);
void srec_flag_op(cpu_t *c, int op);

/* sentinel return address: guest code returning here unwinds to the host */
#define SREC_HOST_SENTINEL 0x00000FFCu

/* dispatcher */
typedef void (*fn_t)(cpu_t *);
typedef struct srec_fn_entry { uint32_t addr; fn_t fn; } srec_fn_entry;
typedef struct srec_thunk_entry { uint32_t addr; fn_t fn; } srec_thunk_entry;
/* perf-agent: the shadow call stack push/pop are inlined here: they run on
 * every guest call/ret (SREC_DO_CALL / SREC_RET) and sampling put them at ~7%
 * of the world frame as out-of-line calls.  The arrays live in srec_core.c. */
#define SREC_SHADOW_MAX 192
#define SREC_SHADOW_THREADS 8
extern uint32_t srec_shadow_ring[SREC_SHADOW_THREADS][SREC_SHADOW_MAX];
extern unsigned srec_shadow_len[SREC_SHADOW_THREADS];
static inline void srec_shadow_push(uint32_t ret) {
  unsigned t = srec_current_thread & (SREC_SHADOW_THREADS - 1u);
  unsigned n = srec_shadow_len[t];
  srec_perf_inc(SREC_PB_SHADOW);
  if (n < SREC_SHADOW_MAX) srec_shadow_ring[t][n] = ret;
  srec_shadow_len[t] = n + 1u;
}
static inline void srec_shadow_pop(void) {
  unsigned t = srec_current_thread & (SREC_SHADOW_THREADS - 1u);
  srec_perf_inc(SREC_PB_SHADOW);
  if (srec_shadow_len[t]) srec_shadow_len[t]--;
}
void srec_shadow_dump(const char *why);
unsigned srec_shadow_depth(void);
void srec_dispatch(cpu_t *cpu);
int srec_is_thunk(uint32_t pc);
void srec_invoke_thunk(cpu_t *c, uint32_t pc);
void srec_entry(cpu_t *cpu);
void srec_run_module(cpu_t *cpu, uint32_t guest_entry);

/* ---- runtime-registered guest thunks (port/extthunk) --------------------
 * The import thunks above are generated at translation time and live at a fixed
 * range.  wglGetProcAddress needs the opposite: a guest-callable address for a
 * function discovered at run time.  port/extthunk reserves a second range and
 * installs these two hooks (see port/extthunk/README.md); NULL means "no
 * runtime thunks in this build", which is exactly the old behaviour.
 *
 * Defining SREC_EXT_THUNK_HOOKS is how extthunk.c knows the patch is applied:
 * without it extthunk_register() refuses to hand out addresses nothing can
 * dispatch. */
#define SREC_EXT_THUNK_HOOKS 1
extern int (*srec_ext_is_thunk)(uint32_t pc);
extern void (*srec_ext_invoke_thunk)(cpu_t *c, uint32_t pc);

void srec_logf(const char *fmt, ...);
extern int srec_trace;
extern const char *srec_halt_reason;
void srec_set_halt(cpu_t *c, const char *why);      /* 1 = log guest/import activity */
extern int srec_vclock;

/* ---- translator-audit harness (docs/evidence/translator_audit_patches.md) --
 * srec_gate_fp: gate fingerprint probes, compiled in but OFF unless the host
 * sets SREC_GATE_FP=1; emits one `gate-fp ...` line per stage transition, every
 * 2048 frames and at halt.  srec_audit_old: per-fix revert mask, set with
 * SREC_AUDIT_OLD=0x... so an audit fix can be reverted individually at run time
 * without editing or rebuilding: a fixed site tests
 *   if (!SREC_AUDIT_OLD(BIT)) { fixed behaviour } else { old behaviour }  */
extern int srec_gate_fp;
extern unsigned srec_audit_old;
#define SREC_AUDIT_OLD(bit) ((srec_audit_old >> ((bit) & 31)) & 1u)
extern uint64_t srec_vclock_us;
uint64_t srec_vclock_now_us(void);
uint64_t srec_vclock_query(void);
void srec_vclock_skip(uint64_t us);
extern unsigned srec_vclock_step_us;
void srec_vclock_advance(void);
extern uint32_t srec_last_guest_pc;
extern uint32_t srec_last_guest_esp;
extern unsigned srec_trace_budget;      /* dispatch lines */
extern unsigned srec_trace_import_budget;
void *srec_alloc(size_t n);

/* platform hooks supplied by the host/apk layer */
uint64_t srec_os_ticks(void);

/* ---- macros used by generated code ---- */

#define GPR(c, i) (((uint32_t *)&(c)->eax)[i])
static inline void srec_push32(cpu_t *c, uint32_t v) {
  c->esp -= 4;
  ST32(c, c->esp, v);
}
static inline uint32_t srec_pop32(cpu_t *c) {
  uint32_t v = (uint32_t)LD32(c, c->esp);
  c->esp += 4;
  return v;
}
static inline uint16_t srec_pop16(cpu_t *c) {
  uint16_t v = (uint16_t)LD16(c, c->esp);
  c->esp += 2;
  return v;
}
#define PUSH32(c, v) srec_push32((c), (uint32_t)(v))
#define POP32(c) srec_pop32(c)
#define POP16(c) srec_pop16(c)

/* 64-bit little-endian load/store through guest memory */
static inline uint64_t srec_ld64(cpu_t *c, uint32_t a) {
  uint64_t lo = (uint32_t)LD32(c, a);
  uint64_t hi = (uint32_t)LD32(c, a + 4);
  return lo | (hi << 32);
}
static inline void srec_st64(cpu_t *c, uint32_t a, uint64_t v) {
  ST32(c, a, (uint32_t)v);
  ST32(c, a + 4, (uint32_t)(v >> 32));
}
#define LD64(c, a) srec_ld64((c), (uint32_t)(a))
#define ST64(c, a, v) srec_st64((c), (uint32_t)(a), (uint64_t)(v))

/* sized guest load/store used by string instructions */
static inline uint32_t srec_ldsize(cpu_t *c, uint32_t a, int size) {
  switch (size) {
    case 1: return (uint32_t)(uint8_t)LD8(c, a);
    case 2: return (uint32_t)(uint16_t)LD16(c, a);
    default: return (uint32_t)LD32(c, a);
  }
}
static inline void srec_stsize(cpu_t *c, uint32_t a, uint32_t v, int size) {
  switch (size) {
    case 1: ST8(c, a, (uint8_t)v); break;
    case 2: ST16(c, a, (uint16_t)v); break;
    default: ST32(c, a, v); break;
  }
}

/* image-relative data address -> absolute guest address */
#define IMGADR(rel) ((cpu->img_base + (uint32_t)(rel)))

#define SREC_TRAP(c, where) do { srec_logf("TRAP at %x\n", (unsigned)(where)); \
  (c)->halt = 1; return; } while (0)

/* Refused guest instruction: the translator could not translate these bytes
 * (unsupported opcode, undecodable block start, or a stub entry).  Log the guest
 * address AND the opcode bytes so the run names the exact instruction instead of
 * stopping on a bare address; then halt.  A silent no-op (an empty body, or a
 * `ret` where retail has real code) would be far worse than this trap, because it
 * looks like success - see docs/evidence/translator_audit.md (2026-12-01). */
#define SREC_TRAP_OP(c, where, b0, b1, b2, b3, b4, b5, b6, b7) do { \
  srec_logf("TRAP at %x op=%02x %02x %02x %02x %02x %02x %02x %02x\n", \
            (unsigned)(where), (unsigned)(b0), (unsigned)(b1), (unsigned)(b2), \
            (unsigned)(b3), (unsigned)(b4), (unsigned)(b5), (unsigned)(b6), \
            (unsigned)(b7)); \
  (c)->halt = 1; return; } while (0)

#ifdef SREC_NO_INLINE_FAST
#define SREC_FLAGS_LOGIC(c, r, bits) set_flags_result((c), 0, 0, (uint32_t)(r), (bits), OP_F_LOGIC)
#define SREC_FLAGS_ADD(c, a, b, r, bits) set_flags_result((c), (uint32_t)(a), (uint32_t)(b), (uint32_t)(r), (bits), OP_F_ADD)
#define SREC_FLAGS_SUB(c, a, b, r, bits) set_flags_result((c), (uint32_t)(a), (uint32_t)(b), (uint32_t)(r), (bits), OP_F_SUB)
#define SREC_FLAGS_INC(c, a, r, bits) set_flags_result((c), (uint32_t)(a), 1, (uint32_t)(r), (bits), OP_F_ADD)
#define SREC_FLAGS_DEC(c, a, r, bits) set_flags_result((c), (uint32_t)(a), 1, (uint32_t)(r), (bits), OP_F_SUB)
#else
#define SREC_FLAGS_LOGIC(c, r, bits) srec_set_flags_fast((c), 0, 0, (uint32_t)(r), (bits), OP_F_LOGIC)
#define SREC_FLAGS_ADD(c, a, b, r, bits) srec_set_flags_fast((c), (uint32_t)(a), (uint32_t)(b), (uint32_t)(r), (bits), OP_F_ADD)
#define SREC_FLAGS_SUB(c, a, b, r, bits) srec_set_flags_fast((c), (uint32_t)(a), (uint32_t)(b), (uint32_t)(r), (bits), OP_F_SUB)
#define SREC_FLAGS_INC(c, a, r, bits) srec_set_flags_fast((c), (uint32_t)(a), 1, (uint32_t)(r), (bits), OP_F_ADD)
#define SREC_FLAGS_DEC(c, a, r, bits) srec_set_flags_fast((c), (uint32_t)(a), 1, (uint32_t)(r), (bits), OP_F_SUB)
#endif

/* ---- x87 convenience (generated code uses these) ---- */
#define X87_ST(n) (*x87_st(&cpu->fpu, (n)))
#define X87_PUSH(c, v) x87_push(&(c)->fpu, (x87_t)(v))
#define X87_POP(c) x87_pop(&(c)->fpu)
/* fnstsw ax: status word goes into AX */
#define X87_FSTSW(c) do { uint16_t srec_sw_; x87_fstsw16(&(c)->fpu, &srec_sw_); \
  (c)->eax = ((c)->eax & 0xFFFF0000u) | (uint32_t)srec_sw_; } while (0)

/* ---- transfer / dispatch ------------------------------------------------
 * Generated code never calls the dispatcher: it stores the next guest address in
 * cpu->pc and returns, and the trampoline loop in srec_dispatch() picks it up.
 * This keeps native stack usage constant no matter how deep the guest nests.
 */
#define SREC_JUMP(c) return
#define SREC_RET(c) do { srec_shadow_pop(); (c)->pc = (uint32_t)POP32(c); return; } while (0)
/* guest call: push the return address, aim at the callee (or run the import
 * thunk inline, which pops its own arguments and leaves pc at the return) */
#define SREC_DO_CALL(c, ret, target) do { \
  uint32_t t_ = (uint32_t)(target); \
  srec_shadow_push((ret)); \
  PUSH32((c), (ret)); \
  if (srec_is_thunk(t_)) { srec_invoke_thunk((c), t_); } \
  else { (c)->pc = t_; } \
  return; } while (0)
/* transfer into a region without a decoded block */
#define SREC_TAIL_DISPATCH(c, t) do { (c)->pc = (uint32_t)(t); return; } while (0)
#define SREC_RETURN_OR_DISPATCH(c) return

#define CC_O  (cpu->of)
#define CC_NO (!cpu->of)
#define CC_B  (cpu->cf)
#define CC_AE (!cpu->cf)
#define CC_E  (cpu->zf)
#define CC_NE (!cpu->zf)
#define CC_BE (cpu->cf || cpu->zf)
#define CC_A  (!cpu->cf && !cpu->zf)
#define CC_S  (cpu->sf)
#define CC_NS (!cpu->sf)
#define CC_P  (cpu->pf)
#define CC_NP (!cpu->pf)
#define CC_L  (cpu->sf != cpu->of)
#define CC_GE (cpu->sf == cpu->of)
#define CC_LE (cpu->zf || (cpu->sf != cpu->of))
#define CC_G  (!cpu->zf && (cpu->sf == cpu->of))

#endif
