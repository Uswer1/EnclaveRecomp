/* Extra x87/SSE helpers referenced by generated code. */
#include "fpu.h"
#include "../perf.h"   /* host-only profiler (no-op on device) */

#define XMM(f, i) ((i) == 8 ? (f)->scratch : (f)->xmm[(i) & 7])

void x87_init(srec_fpu_t *f) {
  for (int i = 0; i < SREC_X87_SLOTS; i++) f->st[i] = 0;
  f->ftop = 0;
  f->fdepth = 0;
  f->fcw = 0x037F;
  f->fstat = 0;
  for (int i = 0; i < 8; i++)
    for (int k = 0; k < 16; k++) f->xmm[i][k] = 0;
  for (int k = 0; k < 16; k++) f->scratch[k] = 0;
}

/* fcomi/fucomi: ZF/PF/CF from the compare, returned packed low-to-high */
uint32_t x87_compare_eflags(srec_fpu_t *f, x87_t a, x87_t b) { srec_perf_inc(SREC_PB_X87_CMP);
  uint32_t zf = 0, pf = 0, cf = 0;
  if (a != a || b != b) { zf = 1; pf = 1; cf = 1; }
  else if (a > b) { /* all clear */ }
  else if (a < b) { cf = 1; }
  else { zf = 1; }
  return zf | (pf << 1) | (cf << 2);
}

static uint64_t ld64(const void *p) {
  uint64_t v;
  const unsigned char *b = (const unsigned char *)p;
  v = (uint64_t)b[0] | ((uint64_t)b[1] << 8) | ((uint64_t)b[2] << 16) |
      ((uint64_t)b[3] << 24) | ((uint64_t)b[4] << 32) | ((uint64_t)b[5] << 40) |
      ((uint64_t)b[6] << 48) | ((uint64_t)b[7] << 56);
  return v;
}
static void st64(void *p, uint64_t v) {
  unsigned char *b = (unsigned char *)p;
  for (int i = 0; i < 8; i++) b[i] = (unsigned char)(v >> (8 * i));
}
static float ld_f32(const void *p) {
  union { uint32_t u; float f; } x;
  x.u = (uint32_t)ld64(p);
  return x.f;
}
static void st_f32(void *p, float v) {
  union { uint32_t u; float f; } x;
  x.f = v;
  st64(p, x.u);
}
static double ld_f64(const void *p) {
  union { uint64_t u; double d; } x;
  x.u = ld64(p);
  return x.d;
}
static void st_f64(void *p, double v) {
  union { uint64_t u; double d; } x;
  x.d = v;
  st64(p, x.u);
}

/* load N bytes (4, 8 or 16) of guest memory into the scratch slot */
void xmm_load_tmp(srec_fpu_t *f, const void *src, int n) { srec_perf_inc(SREC_PB_XMM);
  const unsigned char *s = (const unsigned char *)src;
  for (int i = 0; i < n && i < 16; i++) f->scratch[i] = s[i];
}
void mmx_load_tmp(srec_fpu_t *f, const void *src) { srec_perf_inc(SREC_PB_XMM); xmm_load_tmp(f, src, 8); }

void xmm_get_f32(srec_fpu_t *f, int reg, float *out) { srec_perf_inc(SREC_PB_XMM); *out = ld_f32(&XMM(f, reg)[0]); }
void xmm_put_f32(srec_fpu_t *f, int reg, float v) { srec_perf_inc(SREC_PB_XMM); st_f32(&XMM(f, reg)[0], v); }
void xmm_get_f64(srec_fpu_t *f, int reg, double *out) { srec_perf_inc(SREC_PB_XMM); *out = ld_f64(&XMM(f, reg)[0]); }
void xmm_put_f64(srec_fpu_t *f, int reg, double v) { srec_perf_inc(SREC_PB_XMM); st_f64(&XMM(f, reg)[0], v); }

/* audit A08 (bit 11), see fpu.h: zero the lanes a *memory* form of MOVD/MOVQ/
 * MOVSS/MOVSD does not write.  MOVD to an MMX register is different and stays on
 * mmx_set64: there the architectural write is 32 bits and the upper 32 bits of
 * the 64-bit MMX register are zeroed, which a 64-bit store already does. */
void xmm_set32_zero(srec_fpu_t *f, int reg, uint32_t v) { srec_perf_inc(SREC_PB_XMM);
  unsigned char *r = &XMM(f, reg)[0];
  for (int i = 0; i < 16; i++) r[i] = 0;
  for (int i = 0; i < 4; i++) r[i] = (unsigned char)(v >> (8 * i));
}
void xmm_set64_zero(srec_fpu_t *f, int reg, uint64_t v) { srec_perf_inc(SREC_PB_XMM);
  unsigned char *r = &XMM(f, reg)[0];
  for (int i = 0; i < 16; i++) r[i] = 0;
  for (int i = 0; i < 8; i++) r[i] = (unsigned char)(v >> (8 * i));
}
void xmm_put_f32_zero(srec_fpu_t *f, int reg, float v) { srec_perf_inc(SREC_PB_XMM);
  union { uint32_t u; float fl; } x;
  x.fl = v;
  xmm_set32_zero(f, reg, x.u);
}
void xmm_put_f64_zero(srec_fpu_t *f, int reg, double v) { srec_perf_inc(SREC_PB_XMM);
  union { uint64_t u; double d; } x;
  x.d = v;
  xmm_set64_zero(f, reg, x.u);
}

int sse_movmskps(srec_fpu_t *f, int reg) { srec_perf_inc(SREC_PB_XMM);
  int m = 0;
  for (int i = 0; i < 4; i++) {
    union { uint32_t u; float fl; } x;
    x.u = (uint32_t)ld64(&XMM(f, reg)[i * 4]);
    if (x.u >> 31) m |= 1 << i;
  }
  return m;
}
int sse_pmovmskb(srec_fpu_t *f, int reg) { srec_perf_inc(SREC_PB_XMM);
  int m = 0;
  for (int i = 0; i < 8; i++) if (XMM(f, reg)[i] & 0x80) m |= 1 << i;
  return m;
}
uint32_t sse_pextrw(srec_fpu_t *f, int reg, int idx) { srec_perf_inc(SREC_PB_XMM);
  uint64_t v = ld64(&XMM(f, reg)[0]);
  return (uint32_t)((v >> (16 * idx)) & 0xFFFF);
}
void sse_pinsrw(srec_fpu_t *f, int reg, uint64_t value, int idx) { srec_perf_inc(SREC_PB_XMM);
  uint64_t v = ld64(&XMM(f, reg)[0]);
  uint64_t mask = 0xFFFFULL << (16 * idx);
  v = (v & ~mask) | (((value & 0xFFFF) << (16 * idx)) & mask);
  st64(&XMM(f, reg)[0], v);
}

void sse_pshufd(srec_fpu_t *f, int dst, int src, int imm) { srec_perf_inc(SREC_PB_XMM);
  uint32_t in[4], out[4];
  for (int i = 0; i < 4; i++) in[i] = (uint32_t)ld64(&XMM(f, src)[i < 2 ? 0 : 8]) >>
                                     (32 * (i & 1));
  for (int i = 0; i < 4; i++) out[i] = in[(imm >> (2 * i)) & 3];
  for (int i = 0; i < 4; i++) {
    uint64_t *slot = (uint64_t *)&XMM(f, dst)[i < 2 ? 0 : 8];
    uint64_t v = *slot;
    if ((i & 1) == 0) v = (v & 0xFFFFFFFF00000000ULL) | out[i];
    else v = (v & 0x00000000FFFFFFFFULL) | ((uint64_t)out[i] << 32);
    *slot = v;
  }
}

/* movhlps (high->low) / movlhps (low->high) */
void sse_movhl(srec_fpu_t *f, int dst, int src, int high_to_low) { srec_perf_inc(SREC_PB_XMM);
  if (high_to_low) {
    st64(&XMM(f, dst)[0], ld64(&XMM(f, src)[8]));
  } else {
    st64(&XMM(f, dst)[8], ld64(&XMM(f, src)[0]));
  }
}

/* movhps/movlps: one 64-bit half between an xmm register and memory */
void sse_mem_half(srec_fpu_t *f, int reg, void *mem, int width, int high, int store) { srec_perf_inc(SREC_PB_XMM);
  int off = high ? 8 : 0;
  unsigned char *m = (unsigned char *)mem;
  unsigned char *r = &XMM(f, reg)[off];
  if (store) for (int i = 0; i < width; i++) m[i] = r[i];
  else for (int i = 0; i < width; i++) r[i] = m[i];
}

/* conversions */
void sse_cvt_op(srec_fpu_t *f, int op, int dst, int src) { srec_perf_inc(SREC_PB_XMM);
  switch (op) {
    case 0: { /* cvtss2sd */
      float v = ld_f32(&XMM(f, src)[0]);
      st_f64(&XMM(f, dst)[0], (double)v);
      break; }
    case 1: { /* cvtsd2ss */
      double v = ld_f64(&XMM(f, src)[0]);
      st_f32(&XMM(f, dst)[0], (float)v);
      break; }
    case 2: { /* cvtsi2ss */
      int32_t v = (int32_t)ld64(&XMM(f, src)[0]);
      st_f32(&XMM(f, dst)[0], (float)v);
      break; }
    case 3: { /* cvtsi2sd */
      int32_t v = (int32_t)ld64(&XMM(f, src)[0]);
      st_f64(&XMM(f, dst)[0], (double)v);
      break; }
    case 4: case 5: { /* cvtss2si / cvttss2si */
      float v = ld_f32(&XMM(f, src)[0]);
      st64(&XMM(f, dst)[0], (uint64_t)(int64_t)(op == 4 ? (int32_t)(v < 0 ? v - 0.5f : v + 0.5f)
                                                     : (int32_t)v));
      break; }
    case 6: case 7: { /* cvtsd2si / cvttsd2si */
      double v = ld_f64(&XMM(f, src)[0]);
      st64(&XMM(f, dst)[0], (uint64_t)(int64_t)(op == 6 ? (int32_t)(v < 0 ? v - 0.5 : v + 0.5)
                                                     : (int32_t)v));
      break; }
    case 8: { /* cvtps2pd: 2 floats -> 2 doubles */
      float a = ld_f32(&XMM(f, src)[0]), b = ld_f32(&XMM(f, src)[4]);
      st_f64(&XMM(f, dst)[0], (double)a);
      st_f64(&XMM(f, dst)[8], (double)b);
      break; }
    case 9: { /* cvtpd2ps */
      double a = ld_f64(&XMM(f, src)[0]), b = ld_f64(&XMM(f, src)[8]);
      st_f32(&XMM(f, dst)[0], (float)a);
      st_f32(&XMM(f, dst)[4], (float)b);
      break; }
    case 10: { /* cvtdq2ps */
      for (int i = 0; i < 4; i++)
        st_f32(&XMM(f, dst)[i * 4], (float)(int32_t)((uint32_t)ld64(
            &XMM(f, src)[i < 2 ? 0 : 8]) >> (32 * (i & 1))));
      break; }
    case 11: { /* cvttps2dq */
      for (int i = 0; i < 4; i++) {
        int32_t iv = (int32_t)ld_f32(&XMM(f, src)[i * 4]);
        st64(&XMM(f, dst)[i < 2 ? 0 : 8] + ((i & 1) ? 4 : 0), 0);
        unsigned char *d = &XMM(f, dst)[i * 4];
        for (int k = 0; k < 4; k++) d[k] = (unsigned char)((uint32_t)iv >> (8 * k));
      }
      break; }
    case 12: { /* cvtdq2pd */
      int32_t a = (int32_t)ld64(&XMM(f, src)[0]);
      int32_t b = (int32_t)(ld64(&XMM(f, src)[0]) >> 32);
      st_f64(&XMM(f, dst)[0], (double)a);
      st_f64(&XMM(f, dst)[8], (double)b);
      break; }
    case 13: case 14: { /* cvtpd2dq / cvttpd2dq */
      for (int i = 0; i < 2; i++) {
        double v = ld_f64(&XMM(f, src)[i * 8]);
        int32_t iv = (int32_t)(op == 13 ? (v < 0 ? v - 0.5 : v + 0.5) : v);
        unsigned char *d = &XMM(f, dst)[i * 4];
        for (int k = 0; k < 4; k++) d[k] = (unsigned char)((uint32_t)iv >> (8 * k));
      }
      break; }
  }
}

void sse_approx(srec_fpu_t *f, int op, int dst, int src) { srec_perf_inc(SREC_PB_XMM);
  for (int i = 0; i < 4; i++) {
    float v = ld_f32(&XMM(f, src)[i * 4]);
    float r = v;
    if (op == 0) r = v > 0 ? (float)(1.0 / x87_sqrt((x87_t)v)) : 0;
    else if (op == 1) r = v != 0 ? 1.0f / v : 0;
    else if (op == 2) r = v > 0 ? (float)x87_sqrt((x87_t)v) : 0;
    st_f32(&XMM(f, dst)[i * 4], r);
  }
}

void sse_approx_scalar(srec_fpu_t *f, int op, int dst, int src) { srec_perf_inc(SREC_PB_XMM);
  float v = ld_f32(&XMM(f, src)[0]);
  float r = v;
  if (op == 0) r = v > 0 ? (float)(1.0 / x87_sqrt((x87_t)v)) : 0;
  else if (op == 1) r = v != 0 ? 1.0f / v : 0;
  st_f32(&XMM(f, dst)[0], r);
}

/* ---------------------------------------------------------- 80-bit extended
 * The game stores temporaries as `long double` (10 bytes) in a few places.
 * x87_t is double here, so the value is converted with correct rounding to
 * double; only the ~64-bit mantissa is representable, which matches the
 * precision the game itself depends on.
 */
extern unsigned char *srec_guest_mem;
extern uint32_t srec_guest_mem_size;

x87_t x87_ld_f80(srec_fpu_t *f, uint32_t addr) { srec_perf_inc(SREC_PB_X87_LD);
  (void)f;
  if (addr + 10 > srec_guest_mem_size) return 0;
  const unsigned char *p = srec_guest_mem + addr;
  uint64_t mant = 0;
  for (int i = 7; i >= 0; i--) mant = (mant << 8) | p[i];
  uint16_t se = (uint16_t)(p[8] | (p[9] << 8));
  int exp = se & 0x7FFF;
  int sign = se >> 15;
  if (exp == 0 && mant == 0) return 0;
  if (exp == 0x7FFF) return mant ? (x87_t)(0.0 / 0.0) : (x87_t)(sign ? -1e308 * 10 : 1e308 * 10);
  /* value = mant * 2^(exp - 16383 - 63) */
  x87_t v = (x87_t)mant;
  int e = exp - 16383 - 63;
  x87_t scale = 1.0;
  x87_t base = e < 0 ? 0.5 : 2.0;
  int k = e < 0 ? -e : e;
  while (k) {
    if (k & 1) scale *= base;
    base *= base;
    k >>= 1;
  }
  v *= scale;
  return sign ? -v : v;
}

void x87_st_f80(srec_fpu_t *f, uint32_t addr, x87_t v) { srec_perf_inc(SREC_PB_X87_STORE);
  (void)f;
  if (addr + 10 > srec_guest_mem_size) return;
  unsigned char *p = srec_guest_mem + addr;
  int sign = (v < 0);
  x87_t a = sign ? -v : v;
  if (a == 0) {
    for (int i = 0; i < 10; i++) p[i] = 0;
    return;
  }
  /* normalise into [1,2) and build the exponent */
  int e2 = 0;
  while (a >= 2.0) { a *= 0.5; e2++; }
  while (a < 1.0) { a *= 2.0; e2--; }
  /* 80-bit extended stores an explicit integer bit: for a value normalised to
   * [1,2) the 64-bit significand is a * 2^63, not a * 2^64.  The old a * 2^64
   * made every fstp xword / fld xword round-trip lose a factor of two (it also
   * wrapped for a >= 1).  The engine's CRT fmod spills its operands through
   * this path, so the sky animation lookup got a wrong remainder. */
  uint64_t mant = (uint64_t)(a * 9223372036854775808.0); /* a * 2^63 */
  uint16_t se = (uint16_t)(((sign ? 1 : 0) << 15) | ((e2 + 16383) & 0x7FFF));
  for (int i = 0; i < 8; i++) p[i] = (unsigned char)(mant >> (8 * i));
  p[8] = (unsigned char)se;
  p[9] = (unsigned char)(se >> 8);
}
