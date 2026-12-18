/* SSE1 / MMX / 3DNow packed-data helpers for the recompiler runtime.
 *
 * Register model: xmm0..7 are 16 bytes each; MMX registers (mm0..7) and the
 * 3DNow float pairs alias the low 64 bits, which matches real hardware.
 * Packed float ops use float/double arithmetic and therefore round identically
 * to SSE for add/sub/mul/div, which is all the game uses.
 */
#include "fpu.h"
#include "../perf.h"   /* host-only profiler (no-op on device) */

#define XMM(f, i) ((f)->xmm[(i) & 7])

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
  x.u = (uint32_t)ld64(p) & 0xFFFFFFFFu;
  return x.f;
}
static void st_f32(void *p, float v) {
  union { uint32_t u; float f; } x;
  x.f = v;
  unsigned char *b = (unsigned char *)p;
  for (int i = 0; i < 4; i++) b[i] = (unsigned char)(x.u >> (8 * i));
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

void mmx_load64(srec_fpu_t *f, int reg, const void *src) { srec_perf_inc(SREC_PB_XMM);
  st64(&XMM(f, reg)[0], ld64(src));
}
void mmx_store64(srec_fpu_t *f, int reg, void *dst) { srec_perf_inc(SREC_PB_XMM);
  st64(dst, ld64(&XMM(f, reg)[0]));
}
void mmx_set64(srec_fpu_t *f, int reg, uint64_t v) { srec_perf_inc(SREC_PB_XMM); st64(&XMM(f, reg)[0], v); }
uint64_t mmx_get64(srec_fpu_t *f, int reg) { srec_perf_inc(SREC_PB_XMM); return ld64(&XMM(f, reg)[0]); }

void xmm_load128(srec_fpu_t *f, int reg, const void *src) { srec_perf_inc(SREC_PB_XMM);
  const unsigned char *s = (const unsigned char *)src;
  for (int i = 0; i < 16; i++) XMM(f, reg)[i] = s[i];
}
void xmm_store128(srec_fpu_t *f, int reg, void *dst) { srec_perf_inc(SREC_PB_XMM);
  unsigned char *d = (unsigned char *)dst;
  for (int i = 0; i < 16; i++) d[i] = XMM(f, reg)[i];
}

/* ------------------------------------------------------------- arithmetic */
static float f32_op(int op, float a, float b) {
  switch (op) {
    case SREC_FADD: return a + b;
    case SREC_FSUB: return a - b;
    case SREC_FMUL: return a * b;
    case SREC_FDIV: return a / b;
    case SREC_FMIN: return a < b ? a : b;
    case SREC_FMAX: return a > b ? a : b;
  }
  return a;
}
static double f64_op(int op, double a, double b) {
  switch (op) {
    case SREC_FADD: return a + b;
    case SREC_FSUB: return a - b;
    case SREC_FMUL: return a * b;
    case SREC_FDIV: return a / b;
    case SREC_FMIN: return a < b ? a : b;
    case SREC_FMAX: return a > b ? a : b;
  }
  return a;
}

void sse_arith_f32(srec_fpu_t *f, int op, int dst, int src, int lanes) { srec_perf_inc(SREC_PB_XMM);
  for (int i = 0; i < lanes; i++) {
    float b = ld_f32(&XMM(f, src)[i * 4]);
    float a = ld_f32(&XMM(f, dst)[i * 4]);
    st_f32(&XMM(f, dst)[i * 4], f32_op(op, a, b));
  }
}

void sse_arith_f64(srec_fpu_t *f, int op, int dst, int src, int lanes) { srec_perf_inc(SREC_PB_XMM);
  for (int i = 0; i < lanes; i++) {
    double b = ld_f64(&XMM(f, src)[i * 8]);
    double a = ld_f64(&XMM(f, dst)[i * 8]);
    st_f64(&XMM(f, dst)[i * 8], f64_op(op, a, b));
  }
}

/* SSE compare predicates (imm8) */
static int f32_cmp(int p, float a, float b) {
  int unord = (a != a) || (b != b);
  switch (p & 7) {
    case 0: return (a == b);
    case 1: return (a < b) && !unord;
    case 2: return (a <= b) && !unord;
    case 3: return unord;
    case 4: return (a != b) || unord;
    case 5: return !((a < b) && !unord);
    case 6: return !((a <= b) && !unord);
    case 7: return !unord;
  }
  return 0;
}
static int f64_cmp(int p, double a, double b) {
  int unord = (a != a) || (b != b);
  switch (p & 7) {
    case 0: return (a == b);
    case 1: return (a < b) && !unord;
    case 2: return (a <= b) && !unord;
    case 3: return unord;
    case 4: return (a != b) || unord;
    case 5: return !((a < b) && !unord);
    case 6: return !((a <= b) && !unord);
    case 7: return !unord;
  }
  return 0;
}

void sse_cmp_f32(srec_fpu_t *f, int op, int dst, int src, int lanes) { srec_perf_inc(SREC_PB_XMM);
  for (int i = 0; i < lanes; i++) {
    float a = ld_f32(&XMM(f, dst)[i * 4]);
    float b = ld_f32(&XMM(f, src)[i * 4]);
    uint32_t r = f32_cmp(op, a, b) ? 0xFFFFFFFFu : 0u;
    union { uint32_t u; float fl; } x;
    for (int k = 0; k < 4; k++)
      XMM(f, dst)[i * 4 + k] = (uint8_t)(r >> (8 * k));
    (void)x;
  }
}

void sse_cmp_f64(srec_fpu_t *f, int op, int dst, int src, int lanes) { srec_perf_inc(SREC_PB_XMM);
  for (int i = 0; i < lanes; i++) {
    double a = ld_f64(&XMM(f, dst)[i * 8]);
    double b = ld_f64(&XMM(f, src)[i * 8]);
    uint64_t r = f64_cmp(op, a, b) ? 0xFFFFFFFFFFFFFFFFULL : 0ULL;
    for (int k = 0; k < 8; k++)
      XMM(f, dst)[i * 8 + k] = (uint8_t)(r >> (8 * k));
  }
}

/* comiss/ucomiss -> ZF/PF/CF in EFLAGS; returns the packed flag bits */
int sse_comiss(srec_fpu_t *f, int a, int b, int is_double) { srec_perf_inc(SREC_PB_XMM);
  int zf = 0, pf = 0, cf = 0;
  if (is_double) {
    double x = ld_f64(&XMM(f, a)[0]), y = ld_f64(&XMM(f, b)[0]);
    if (x != x || y != y) { zf = 1; pf = 1; cf = 1; }
    else if (x > y) { /* all zero */ }
    else if (x < y) { cf = 1; }
    else { zf = 1; }
  } else {
    float x = ld_f32(&XMM(f, a)[0]), y = ld_f32(&XMM(f, b)[0]);
    if (x != x || y != y) { zf = 1; pf = 1; cf = 1; }
    else if (x > y) { /* all zero */ }
    else if (x < y) { cf = 1; }
    else { zf = 1; }
  }
  return (zf << 6) | (pf << 2) | cf;
}

void sse_shufps(srec_fpu_t *f, int dst, int src, int imm) { srec_perf_inc(SREC_PB_XMM);
  uint8_t tmp[16];
  for (int i = 0; i < 4; i++) {
    int sel = (imm >> (2 * i)) & 3;
    const uint8_t *base = (sel & 2) ? XMM(f, src) : XMM(f, dst);
    int lane = sel & 1;
    /* dst lane i takes source lane (sel) of dst (0,1) or src (2,3) */
    const uint8_t *sp = (sel & 2) ? &XMM(f, src)[lane * 4] : &XMM(f, dst)[lane * 4];
    (void)base;
    for (int k = 0; k < 4; k++) tmp[i * 4 + k] = sp[k];
  }
  for (int i = 0; i < 16; i++) XMM(f, dst)[i] = tmp[i];
}

/* punpck{l,h}{bw,wd,dq}: interleave elements of size `size` bytes */
void sse_punpck(srec_fpu_t *f, int dst, int src, int size, int high) { srec_perf_inc(SREC_PB_XMM);
  uint8_t tmp[16];
  int lanes = 8 / size;           /* per 64-bit half */
  int off = high ? 8 : 0;
  int o = 0;
  for (int h = 0; h < 2; h++) {
    for (int i = 0; i < lanes; i++) {
      const uint8_t *a = &XMM(f, dst)[off + h * 8 + i * size];
      const uint8_t *b = &XMM(f, src)[off + h * 8 + i * size];
      for (int k = 0; k < size; k++) tmp[o + k] = a[k];
      o += size;
      for (int k = 0; k < size; k++) tmp[o + k] = b[k];
      o += size;
    }
  }
  for (int i = 0; i < o; i++) XMM(f, dst)[i] = tmp[i];
}

static uint64_t shift64(uint64_t v, int count, int bytes, int arith) {
  if (count >= 64) count = 63;
  switch (bytes) {
    case 2: {
      uint64_t r = 0;
      for (int i = 0; i < 4; i++) {
        uint16_t a = (uint16_t)(v >> (16 * i));
        uint16_t s;
        if (arith) s = (uint16_t)((int16_t)a >> count);
        else s = (uint16_t)(a >> count);
        r |= (uint64_t)s << (16 * i);
      }
      return r;
    }
    case 4: {
      uint64_t r = 0;
      for (int i = 0; i < 2; i++) {
        uint32_t a = (uint32_t)(v >> (32 * i));
        uint32_t s = arith ? (uint32_t)((int32_t)a >> count) : (a >> count);
        r |= (uint64_t)s << (32 * i);
      }
      return r;
    }
    default:
      return v >> count;
  }
}

void sse_pshift(srec_fpu_t *f, int dst, int bytes, int count, int arith) { srec_perf_inc(SREC_PB_XMM);
  uint64_t lo = ld64(&XMM(f, dst)[0]);
  uint64_t hi = ld64(&XMM(f, dst)[8]);
  st64(&XMM(f, dst)[0], shift64(lo, count, bytes, arith));
  st64(&XMM(f, dst)[8], shift64(hi, count, bytes, arith));
}

void sse_padd(srec_fpu_t *f, int dst, int src, int bytes) { srec_perf_inc(SREC_PB_XMM);
  int n = 8 / bytes;
  uint8_t tmp[16];
  for (int h = 0; h < 2; h++) {
    for (int i = 0; i < n; i++) {
      int off = h * 8 + i * bytes;
      uint64_t a = 0, b = 0;
      for (int k = bytes - 1; k >= 0; k--) {
        a = (a << 8) | XMM(f, dst)[off + k];
        b = (b << 8) | XMM(f, src)[off + k];
      }
      uint64_t mask = bytes == 8 ? ~0ULL : ((1ULL << (bytes * 8)) - 1);
      uint64_t r = (a + b) & mask;
      for (int k = 0; k < bytes; k++) tmp[off + k] = (uint8_t)(r >> (8 * k));
    }
  }
  for (int i = 0; i < 16; i++) XMM(f, dst)[i] = tmp[i];
}

void sse_psub(srec_fpu_t *f, int dst, int src, int bytes) { srec_perf_inc(SREC_PB_XMM);
  int n = 8 / bytes;
  uint8_t tmp[16];
  for (int h = 0; h < 2; h++) {
    for (int i = 0; i < n; i++) {
      int off = h * 8 + i * bytes;
      uint64_t a = 0, b = 0;
      for (int k = bytes - 1; k >= 0; k--) {
        a = (a << 8) | XMM(f, dst)[off + k];
        b = (b << 8) | XMM(f, src)[off + k];
      }
      uint64_t mask = bytes == 8 ? ~0ULL : ((1ULL << (bytes * 8)) - 1);
      uint64_t r = (a - b) & mask;
      for (int k = 0; k < bytes; k++) tmp[off + k] = (uint8_t)(r >> (8 * k));
    }
  }
  for (int i = 0; i < 16; i++) XMM(f, dst)[i] = tmp[i];
}

void sse_pand(srec_fpu_t *f, int dst, int src, int mode) { srec_perf_inc(SREC_PB_XMM);
  for (int i = 0; i < 16; i++) {
    uint8_t a = XMM(f, dst)[i], b = XMM(f, src)[i];
    XMM(f, dst)[i] = (uint8_t)(mode == 0 ? (a & b) : mode == 1 ? ((~a) & b)
                                        : mode == 2 ? (a | b) : (a ^ b));
  }
}

/* packs: 0 = packssdw, 1 = packsswb, 2 = packuswb */
void sse_pack(srec_fpu_t *f, int dst, int src, int mode) { srec_perf_inc(SREC_PB_XMM);
  uint32_t d32[4], s32[4];
  for (int i = 0; i < 4; i++) {
    uint64_t v = ld64(&XMM(f, dst)[i < 2 ? 0 : 8]);
    d32[i] = (uint32_t)(v >> (32 * (i & 1)));
    v = ld64(&XMM(f, src)[i < 2 ? 0 : 8]);
    s32[i] = (uint32_t)(v >> (32 * (i & 1)));
  }
  uint8_t tmp[16];
  if (mode == 0) { /* packssdw: 4 dwords -> 8 words with saturation */
    int idx = 0;
    for (int half = 0; half < 2; half++) {
      for (int i = 0; i < 2; i++) {
        int32_t v = (int32_t)(half == 0 ? d32[i] : s32[i]);
        if (v > 32767) v = 32767;
        if (v < -32768) v = -32768;
        uint16_t w = (uint16_t)(int16_t)v;
        tmp[idx++] = (uint8_t)(w & 0xFF);
        tmp[idx++] = (uint8_t)(w >> 8);
        /* second dword of the same half follows */
        int32_t v2 = (int32_t)(half == 0 ? d32[i + 2] : s32[i + 2]);
        if (v2 > 32767) v2 = 32767;
        if (v2 < -32768) v2 = -32768;
        uint16_t w2 = (uint16_t)(int16_t)v2;
        tmp[idx++] = (uint8_t)(w2 & 0xFF);
        tmp[idx++] = (uint8_t)(w2 >> 8);
      }
    }
  } else if (mode == 1) { /* packsswb */
    int idx = 0;
    for (int half = 0; half < 2; half++)
      for (int i = 0; i < 2; i++)
        for (int j = 0; j < 4; j++) {
          uint64_t v = ld64(&XMM(f, half == 0 ? dst : src)[i * 8]);
          int16_t w = (int16_t)(v >> (16 * j));
          if (w > 127) w = 127;
          if (w < -128) w = -128;
          tmp[idx++] = (uint8_t)(int8_t)w;
        }
  } else { /* packuswb */
    int idx = 0;
    for (int half = 0; half < 2; half++)
      for (int i = 0; i < 2; i++)
        for (int j = 0; j < 4; j++) {
          uint64_t v = ld64(&XMM(f, half == 0 ? dst : src)[i * 8]);
          int16_t w = (int16_t)(v >> (16 * j));
          if (w > 255) w = 255;
          if (w < 0) w = 0;
          tmp[idx++] = (uint8_t)w;
        }
  }
  for (int i = 0; i < 16; i++) XMM(f, dst)[i] = tmp[i];
}

void sse_pmaddwd(srec_fpu_t *f, int dst, int src) { srec_perf_inc(SREC_PB_XMM);
  uint32_t out[4];
  for (int h = 0; h < 2; h++) {
    uint64_t a = ld64(&XMM(f, dst)[h * 8]);
    uint64_t b = ld64(&XMM(f, src)[h * 8]);
    int32_t s0 = (int32_t)(int16_t)(a & 0xFFFF) * (int32_t)(int16_t)(b & 0xFFFF);
    int32_t s1 = (int32_t)(int16_t)(a >> 16) * (int32_t)(int16_t)(b >> 16);
    int32_t s2 = (int32_t)(int16_t)(a >> 32) * (int32_t)(int16_t)(b >> 32);
    int32_t s3 = (int32_t)(int16_t)(a >> 48) * (int32_t)(int16_t)(b >> 48);
    out[h * 2 + 0] = (uint32_t)(s0 + s1);
    out[h * 2 + 1] = (uint32_t)(s2 + s3);
  }
  for (int i = 0; i < 4; i++) {
    for (int k = 0; k < 4; k++)
      XMM(f, dst)[i * 4 + k] = (uint8_t)(out[i] >> (8 * k));
  }
}

/* 3DNow! operations on packed float pairs.
 * op: 0 pfadd, 1 pfsub, 2 pfmul, 3 pfsubr, 4 pfacc, 5 pfrcp, 6 pfrcpit1,
 *     7 pfrcpit2, 8 pfrsqrt, 9 pfmax, 10 pfmin, 11 pfrcp (approx)
 */
void sse_3dnow(srec_fpu_t *f, int op, int dst, int src) { srec_perf_inc(SREC_PB_XMM);
  float a0 = ld_f32(&XMM(f, dst)[0]), a1 = ld_f32(&XMM(f, dst)[4]);
  float b0 = ld_f32(&XMM(f, src)[0]), b1 = ld_f32(&XMM(f, src)[4]);
  float r0 = 0, r1 = 0;
  switch (op) {
    case 0: r0 = a0 + b0; r1 = a1 + b1; break;
    case 1: r0 = a0 - b0; r1 = a1 - b1; break;
    case 2: r0 = a0 * b0; r1 = a1 * b1; break;
    case 3: r0 = b0 - a0; r1 = b1 - a1; break;
    case 4: r0 = a0 + a1; r1 = b0 + b1; break;         /* pfacc */
    case 5: case 11: r0 = 1.0f / b0; r1 = 1.0f / b1; break;  /* pfrcp */
    case 6: r0 = a0 * (2.0f - a0 * b0); r1 = a1 * (2.0f - a1 * b1); break;
    case 7: r0 = a0 * (2.0f - a0 * b0); r1 = a1 * (2.0f - a1 * b1); break;
    case 8: r0 = 1.0f / x87_sqrt((x87_t)b0); r1 = 1.0f / x87_sqrt((x87_t)b1);
            break;                                      /* pfrsqrt */
    case 9: r0 = a0 > b0 ? a0 : b0; r1 = a1 > b1 ? a1 : b1; break;
    case 10: r0 = a0 < b0 ? a0 : b0; r1 = a1 < b1 ? a1 : b1; break;
    default: r0 = a0; r1 = a1; break;
  }
  st_f32(&XMM(f, dst)[0], r0);
  st_f32(&XMM(f, dst)[4], r1);
}