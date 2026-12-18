/* x87 FPU + MMX/3DNow + SSE state machine for the recompiler runtime.
 *
 * The game is a 2002 MSVC i386 build: it uses the x87 stack for all scalar
 * math, MMX/3DNow (AMD) for packed 3D vector math, and a little SSE1 for
 * memcpy-sized moves and float compares.  Guest code sees architecturally
 * correct results as long as:
 *   - the x87 stack has 8 slots, a rotate top and the status/control words,
 *   - MMX/3DNow registers alias the low 64 bits of xmm0..7 (as on real CPUs),
 *   - compares produce the C0/C2/C3 bits that fnstsw exposes.
 *
 * Scalar precision: x87 arithmetic is done in `x87_t`, which is double by
 * default (enough for a game; x87 had 64-bit mantissa) and can be switched to
 * long double with -DSREC_X87_LONGDOUBLE for differential testing.
 */
#ifndef SREC_FPU_H
#define SREC_FPU_H

#include <stdint.h>
#include <stddef.h>
#include "../perf.h"   /* host-only counters (no-op on device) */

#ifdef SREC_X87_LONGDOUBLE
typedef long double x87_t;
#else
typedef double x87_t;
#endif

#define SREC_X87_SLOTS 8

typedef struct srec_fpu {
  x87_t st[SREC_X87_SLOTS];   /* physical stack slots, indexed from ftop */
  int ftop;                   /* rotate index of st(0) */
  int fdepth;                 /* number of live stack entries, 0..8 */
  uint16_t fcw;               /* control word */
  uint16_t fstat;             /* status word (condition bits C0..C3 + top) */
  uint8_t xmm[8][16];         /* xmm0..7; MMX/3DNow alias the low 64 bits */
  uint8_t scratch[16];        /* memory-operand staging slot (index 8) */
} srec_fpu_t;

/* ---- x87 stack ----
 * perf-agent: x87_st / x87_push / x87_pop and the simple conversions are
 * `static inline` here instead of out-of-line calls in fpu.c.  Sampling showed
 * the x87 helper calls at ~12% of the world frame (x87_st alone 2.4M calls per
 * frame): a call+ret around 3-5 instructions is most of their cost.  Same
 * arithmetic as the old fpu.c bodies. */
static inline x87_t *x87_st(srec_fpu_t *f, int n) {
  srec_perf_inc(SREC_PB_X87_ST);
  return &f->st[(f->ftop + n) & (SREC_X87_SLOTS - 1)];
}
static inline void x87_push(srec_fpu_t *f, x87_t v) {
  srec_perf_inc(SREC_PB_X87_PUSH);
  f->ftop = (f->ftop - 1) & (SREC_X87_SLOTS - 1);
  if (f->fdepth < SREC_X87_SLOTS) f->fdepth++;
  f->st[f->ftop] = v;
}
static inline x87_t x87_pop(srec_fpu_t *f) {
  x87_t v;
  srec_perf_inc(SREC_PB_X87_POP);
  v = f->st[f->ftop];
  f->ftop = (f->ftop + 1) & (SREC_X87_SLOTS - 1);
  if (f->fdepth > 0) f->fdepth--;
  return v;
}
void x87_setcc(srec_fpu_t *f, int c3, int c2, int c0);
void x87_fxam(srec_fpu_t *f);
void x87_compare(srec_fpu_t *f, x87_t a, x87_t b, int pop_twice);
void x87_fstsw16(srec_fpu_t *f, uint16_t *out);

/* transcendental helpers (defined in fpu.c) */
x87_t x87_sin(x87_t v);
x87_t x87_cos(x87_t v);
x87_t x87_sqrt(x87_t v);
x87_t x87_atan2(x87_t y, x87_t x);
x87_t x87_log2(x87_t v);
x87_t x87_exp2(x87_t v);
x87_t x87_fprem(x87_t a, x87_t b);

/* ---- load/store conversions (inline except the rounding / f80 forms) ---- */
static inline x87_t x87_ld_f32(uint32_t bits) {
  union { uint32_t u; float f; } v;
  srec_perf_inc(SREC_PB_X87_LD);
  v.u = bits;
  return (x87_t)v.f;
}
static inline x87_t x87_ld_f64(uint64_t bits) {
  union { uint64_t u; double d; } v;
  srec_perf_inc(SREC_PB_X87_LD);
  v.u = bits;
  return (x87_t)v.d;
}
static inline x87_t x87_ld_i16(int16_t v) {
  srec_perf_inc(SREC_PB_X87_LD);
  return (x87_t)v;
}
static inline x87_t x87_ld_i32(int32_t v) {
  srec_perf_inc(SREC_PB_X87_LD);
  return (x87_t)v;
}
static inline x87_t x87_ld_i64(int64_t v) {
  srec_perf_inc(SREC_PB_X87_LD);
  return (x87_t)v;
}
static inline uint32_t x87_st_f32(x87_t v) {
  union { uint32_t u; float f; } o;
  srec_perf_inc(SREC_PB_X87_STORE);
  o.f = (float)v;
  return o.u;
}
static inline uint64_t x87_st_f64(x87_t v) {
  union { uint64_t u; double d; } o;
  srec_perf_inc(SREC_PB_X87_STORE);
  o.d = (double)v;
  return o.u;
}
x87_t x87_ld_f80(srec_fpu_t *f, uint32_t addr);
void x87_st_f80(srec_fpu_t *f, uint32_t addr, x87_t v);
int32_t x87_st_i32(x87_t v);
int64_t x87_st_i64(x87_t v);

/* ---- SSE / MMX helpers (fpu_sse.c) ---- */
void mmx_load64(srec_fpu_t *f, int reg, const void *src);
void mmx_store64(srec_fpu_t *f, int reg, void *dst);
void mmx_set64(srec_fpu_t *f, int reg, uint64_t v);
uint64_t mmx_get64(srec_fpu_t *f, int reg);
void xmm_load128(srec_fpu_t *f, int reg, const void *src);
void xmm_store128(srec_fpu_t *f, int reg, void *dst);

/* packed/scalar arithmetic; lanes = 4 (ps), 2 (pd), 1 (ss/sd) */
enum { SREC_FADD = 0, SREC_FSUB, SREC_FMUL, SREC_FDIV, SREC_FMIN, SREC_FMAX };
void sse_arith_f32(srec_fpu_t *f, int op, int dst, int src, int lanes);
void sse_arith_f64(srec_fpu_t *f, int op, int dst, int src, int lanes);
void sse_cmp_f32(srec_fpu_t *f, int op, int dst, int src, int lanes);
void sse_cmp_f64(srec_fpu_t *f, int op, int dst, int src, int lanes);
int sse_comiss(srec_fpu_t *f, int a, int b, int is_double);
void sse_shufps(srec_fpu_t *f, int dst, int src, int imm);
void sse_punpck(srec_fpu_t *f, int dst, int src, int size, int high);
void sse_pshift(srec_fpu_t *f, int dst, int bytes, int count, int arith);
void sse_padd(srec_fpu_t *f, int dst, int src, int bytes);
void sse_psub(srec_fpu_t *f, int dst, int src, int bytes);
void sse_pand(srec_fpu_t *f, int dst, int src, int mode); /* 0 and, 1 andn, 2 or, 3 xor */
void sse_pack(srec_fpu_t *f, int dst, int src, int mode);
void sse_pmaddwd(srec_fpu_t *f, int dst, int src);
void sse_3dnow(srec_fpu_t *f, int op, int dst, int src);

/* ---- helpers used by generated code (fpu_ext.c, fpu_sse.c) ---- */
void x87_init(srec_fpu_t *f);
uint32_t x87_compare_eflags(srec_fpu_t *f, x87_t a, x87_t b);
void xmm_load_tmp(srec_fpu_t *f, const void *src, int n);
void mmx_load_tmp(srec_fpu_t *f, const void *src);
void xmm_get_f32(srec_fpu_t *f, int reg, float *out);
void xmm_put_f32(srec_fpu_t *f, int reg, float v);
void xmm_get_f64(srec_fpu_t *f, int reg, double *out);
void xmm_put_f64(srec_fpu_t *f, int reg, double v);

/* audit A08 (bit 11): the *memory* forms of MOVD/MOVQ/MOVSS/MOVSD write one
 * element and zero the rest of the destination XMM register (Intel SDM:
 * MOVD xmm,m32 -> 127:32 = 0; MOVSS xmm,m32 -> 127:32 = 0; MOVQ/MOVSD xmm,m64
 * -> 127:64 = 0).  The register-to-register forms keep the other lanes, so they
 * keep using xmm_put_f32/f64.  The old runtime wrote only the low element and
 * left stale bytes that a later full-width store would publish. */
void xmm_set32_zero(srec_fpu_t *f, int reg, uint32_t v);
void xmm_set64_zero(srec_fpu_t *f, int reg, uint64_t v);
void xmm_put_f32_zero(srec_fpu_t *f, int reg, float v);
void xmm_put_f64_zero(srec_fpu_t *f, int reg, double v);
int sse_movmskps(srec_fpu_t *f, int reg);
int sse_pmovmskb(srec_fpu_t *f, int reg);
uint32_t sse_pextrw(srec_fpu_t *f, int reg, int idx);
void sse_pinsrw(srec_fpu_t *f, int reg, uint64_t value, int idx);
void sse_pshufd(srec_fpu_t *f, int dst, int src, int imm);
void sse_movhl(srec_fpu_t *f, int dst, int src, int high_to_low);
void sse_mem_half(srec_fpu_t *f, int reg, void *mem, int width, int high, int store);
void sse_cvt_op(srec_fpu_t *f, int op, int dst, int src);
void sse_approx(srec_fpu_t *f, int op, int dst, int src);
void sse_approx_scalar(srec_fpu_t *f, int op, int dst, int src);

#endif /* SREC_FPU_H */
