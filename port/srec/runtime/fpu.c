/* x87 FPU core: stack, conversions, compares, transcendentals.
 *
 * Freestanding (no libm): the handful of transcendental functions the game
 * uses are implemented here on top of the platform's double operations.
 */
#include "fpu.h"
#include "../perf.h"   /* host-only profiler (no-op on device) */

x87_t atan_small(x87_t x); /* forward declaration, defined below */

/* ------------------------------------------------------------------ stack
 * x87_st / x87_push / x87_pop are static inline in fpu.h (perf-agent). */
void x87_setcc(srec_fpu_t *f, int c3, int c2, int c0) { srec_perf_inc(SREC_PB_X87_MISC);
  f->fstat = (uint16_t)((f->fstat & ~0x4500u) | (c3 ? 0x4000u : 0u) |
                        (c2 ? 0x0400u : 0u) | (c0 ? 0x0100u : 0u));
}

void x87_fstsw16(srec_fpu_t *f, uint16_t *out) { srec_perf_inc(SREC_PB_X87_MISC);
  uint16_t top = (uint16_t)((f->ftop & 7) << 11);
  /* TOP in the status word counts the *physical* rotate index. */
  *out = (uint16_t)((f->fstat & ~0x3800u) | top);
}

/* FXAM: classify st(0).  Intel SDM 8.3.10: C3/C2/C0 =
 *   000 unsupported, 001 NaN, 010 normal finite, 011 infinity,
 *   100 zero, 101/111 empty, 110 denormal finite.  C1 is the sign bit.
 * The CRT math dispatchers (MXR's fmod is one) use FXAM to select the
 * handler, so a stale/cleared classification silently sends normal inputs
 * to the exception/unimplemented path instead of the real calculation. */
void x87_fxam(srec_fpu_t *f) { srec_perf_inc(SREC_PB_X87_MISC);
  x87_t v;
  int sign;
  if (f->fdepth <= 0) {
    x87_setcc(f, 1, 1, 1);
    f->fstat &= (uint16_t)~0x0200u;
    return;
  }
  v = *x87_st(f, 0);
  sign = v < 0;
  if (v != v) {
    x87_setcc(f, 0, 0, 1); /* NaN */
  } else if (v * (x87_t)0.0 != (x87_t)0.0) {
    x87_setcc(f, 0, 1, 1); /* infinity */
  } else if (v == (x87_t)0.0) {
    x87_setcc(f, 1, 0, 0); /* zero */
    if (!sign) {
      /* 1 / -0 is -inf; signbit without <math.h> */
      if ((x87_t)1.0 / v < (x87_t)0.0) sign = 1;
    }
  } else {
    x87_t a = v < 0 ? -v : v;
    if (a < (x87_t)2.2250738585072014e-308) {
      x87_setcc(f, 1, 1, 0); /* denormal */
    } else {
      x87_setcc(f, 0, 1, 0); /* normal */
    }
  }
  if (sign) f->fstat |= 0x0200u;
  else f->fstat &= (uint16_t)~0x0200u;
}

/* ------------------------------------------------------------------ compares
 * x87 sets C3/C2/C0 (and IE) for the ordered/unordered relations:
 *   a > b -> C3=0 C2=0 C0=0
 *   a < b -> C3=0 C2=0 C0=1
 *   a = b -> C3=1 C2=0 C0=0
 *   unordered -> C3=1 C2=1 C0=1
 */
static int is_nan(x87_t v) { return v != v; }

void x87_compare(srec_fpu_t *f, x87_t a, x87_t b, int pop_twice) { srec_perf_inc(SREC_PB_X87_CMP);
  if (is_nan(a) || is_nan(b)) {
    x87_setcc(f, 1, 1, 1);
    f->fstat |= 0x0001u; /* IE */
  } else if (a > b) {
    x87_setcc(f, 0, 0, 0);
  } else if (a < b) {
    x87_setcc(f, 0, 0, 1);
  } else {
    x87_setcc(f, 1, 0, 0);
  }
  if (pop_twice) {
    x87_pop(f);
    x87_pop(f);
  }
}

/* -------------------------------------------------------------- conversions
 * x87_ld_f32/f64/i16/i32/i64 and x87_st_f32/f64 are static inline in
 * fpu.h (perf-agent); only the rounding and f80 forms stay out of line. */

/* x87 FIST/FISTP (DB /2, DF /3) convert ST(0) with the CURRENT rounding mode;
 * the default control word 0x037F is round-to-nearest, ties-to-even.  Only
 * FISTTP (DF /1) truncates toward zero.  The old cast truncated always, which
 * broke logic that relies on the rounded value: GameClasses 0x1001919F does
 * `fistp (8.95f * 20.0)` = 178.999996 and expects 179 (ENGINE_PATH JUMP tick). */
static double x87_round_nearest_even(double v) {
  double f, d;
  if (v != v) return v;
  if (v >= 9223372036854775808.0 || v <= -9223372036854775808.0) return v;
  f = (double)(long long)v;             /* toward zero */
  d = v - f;
  if (d > 0.5) f += 1.0;
  else if (d < -0.5) f -= 1.0;
  else if (d == 0.5 || d == -0.5) {     /* tie: to even */
    long long n = (long long)f;
    if (n & 1) f += (d > 0 ? 1.0 : -1.0);
  }
  return f;
}
int32_t x87_st_i32(x87_t v) { srec_perf_inc(SREC_PB_X87_STORE);
  if (v != v || v >= 2147483648.0 || v <= -2147483648.0) return (-2147483647 - 1);
  return (int32_t)x87_round_nearest_even((double)v);
}
int64_t x87_st_i64(x87_t v) { srec_perf_inc(SREC_PB_X87_STORE);
  if (v != v || v >= 9223372036854775808.0 || v <= -9223372036854775808.0)
    return (-9223372036854775807LL - 1);
  return (int64_t)x87_round_nearest_even((double)v);
}

/* ----------------------------------------------------------- transcendentals
 * Implemented from the exponent/mantissa split so no libm is needed.
 */
#define SREC_PI 3.14159265358979323846264338327950288

static x87_t abs_t(x87_t v) { return v < 0 ? -v : v; }

static x87_t frexp_t(x87_t v, int *e) {
  int exp = 0;
  if (v == 0) { *e = 0; return 0; }
  x87_t a = abs_t(v);
  while (a >= 1.0) { a *= 0.5; exp++; }
  while (a < 0.5) { a *= 2.0; exp--; }
  *e = exp;
  return (v < 0 ? -a : a);
}

x87_t x87_sqrt(x87_t v) { srec_perf_inc(SREC_PB_X87_MISC);
  if (v <= 0) return 0;
  /* Newton from a bit-trick seed in double precision */
  union { double d; uint64_t u; } x;
  x.d = (double)v;
  x.u = (x.u >> 1) + 0x1FF8000000000000ULL;
  double r = x.d;
  for (int i = 0; i < 7; i++) r = 0.5 * (r + (double)v / r);
  /* one Newton step in x87 precision */
  x87_t rv = (x87_t)r;
  rv = (rv + v / rv) * 0.5;
  return rv;
}

static x87_t exp_t(x87_t x) {
  /* e^x = 2^(x*log2(e)) */
  const x87_t k = 1.4426950408889634074;
  x87_t y = x * k;
  int n = (int)(y < 0 ? y - 0.5 : y + 0.5);
  x87_t f = (y - n) * 0.6931471805599453094;
  /* e^f via Taylor around 0, |f| <= 0.35 */
  x87_t term = 1.0, sum = 1.0;
  for (int i = 1; i < 18; i++) {
    term *= f / (x87_t)i;
    sum += term;
  }
  /* scale by 2^n */
  x87_t scale = 1.0;
  int e = n < 0 ? -n : n;
  x87_t base = n < 0 ? 0.5 : 2.0;
  while (e) {
    if (e & 1) scale *= base;
    base *= base;
    e >>= 1;
  }
  return sum * scale;
}

x87_t log_t(x87_t v) {
  if (v <= 0) return 0;
  int e;
  x87_t m = frexp_t(v, &e); /* v = m * 2^e, 0.5 <= m < 1 */
  /* EXACT for powers of two: ln(2^n) = n*ln2, and the hardware FYL2X/FLDLN2
   * pair in MCCDyn's SetCompress power-of-two gate relies on that exactness
   * (the atanh series below returns a value a few ulp off, which makes
   * ln(4096)/ln2 truncate to 11 instead of 12).  Integer multiply by the ln2
   * constant reproduces the hardware result to within one rounding. */
  if (m == (x87_t)0.5) return (x87_t)(e - 1) * 0.6931471805599453094;
  /* ln(v) = ln(2)*e + ln(m) ; ln(m) via atanh series on z=(m-1)/(m+1) */
  x87_t z = (m - 1) / (m + 1);
  x87_t z2 = z * z;
  x87_t term = z, sum = z;
  for (int i = 3; i < 40; i += 2) {
    term *= z2;
    sum += term / (x87_t)i;
  }
  return (x87_t)e * 0.6931471805599453094 + 2.0 * sum;
}

x87_t x87_log2(x87_t v) { srec_perf_inc(SREC_PB_X87_MISC);
  if (v <= 0) return 0;
  /* EXACT for powers of two.  Hardware FYL2X of a power of two returns the
   * integer exponent exactly; the generic path below (log_t(v) * log2(e) in
   * 53-bit arithmetic) returns e.g. 11.999999... for v = 4096.  That matters:
   * MCCDyn SetCompress gates a window size with
   *   edx = 1 << (int)log2(size); size -= edx; if (size) throw
   *       "Window size must be a power of 2."
   * so the 11 makes a valid 4096-byte window fail and aborts MODELS/*.XMD
   * loads (no world objects -> no scene -> no draws).  This is a fidelity fix,
   * not an HLE: the x87 instruction is exact in this case. */
  {
    int e;
    x87_t m = frexp_t(v, &e);              /* v = m * 2^e, 0.5 <= m < 1 */
    if (m == (x87_t)0.5) return (x87_t)(e - 1);
  }
  return log_t(v) * 1.4426950408889634074;
}

x87_t x87_exp2(x87_t v) { srec_perf_inc(SREC_PB_X87_MISC);
  return exp_t(v * 0.6931471805599453094);
}

x87_t x87_sin(x87_t v) { srec_perf_inc(SREC_PB_X87_MISC);
  /* reduce into [-pi, pi] */
  const x87_t two_pi = 6.2831853071795864769;
  x87_t n = v / two_pi;
  int k = (int)(n < 0 ? n - 0.5 : n + 0.5);
  x87_t x = v - (x87_t)k * two_pi;
  x87_t x2 = x * x;
  x87_t term = x, sum = x;
  for (int i = 3; i < 30; i += 2) {
    term *= -x2 / ((x87_t)(i - 1) * (x87_t)i);
    sum += term;
  }
  return sum;
}

x87_t x87_cos(x87_t v) { srec_perf_inc(SREC_PB_X87_MISC);
  const x87_t two_pi = 6.2831853071795864769;
  x87_t n = v / two_pi;
  int k = (int)(n < 0 ? n - 0.5 : n + 0.5);
  x87_t x = v - (x87_t)k * two_pi;
  x87_t x2 = x * x;
  x87_t term = 1.0, sum = 1.0;
  for (int i = 2; i < 30; i += 2) {
    term *= -x2 / ((x87_t)(i - 1) * (x87_t)i);
    sum += term;
  }
  return sum;
}

x87_t x87_atan2(x87_t y, x87_t x) { srec_perf_inc(SREC_PB_X87_MISC);
  /* atan via the standard reduction; quadrant from signs of y,x */
  const x87_t pi = SREC_PI;
  if (x == 0) {
    if (y > 0) return pi * 0.5;
    if (y < 0) return -pi * 0.5;
    return 0;
  }
  x87_t a = y / x;
  int neg = a < 0;
  if (neg) a = -a;
  x87_t r;
  if (a > 1.0) {
    r = pi * 0.5 - atan_small(1.0 / a);
  } else {
    r = atan_small(a);
  }
  if (neg) r = -r;
  if (x < 0) r = (y >= 0 ? r + pi : r - pi);
  return r;
}

x87_t x87_fprem(x87_t a, x87_t b) { srec_perf_inc(SREC_PB_X87_MISC);
  if (b == 0) return a;
  x87_t q = a / b;
  /* round toward zero */
  int64_t iq = (int64_t)q;
  return a - (x87_t)iq * b;
}

/* atan on |x| <= 1 with the standard series (converges slowly near 1, so use
 * the argument-halving identity atan(x) = 2*atan(x/(1+sqrt(1+x^2)))). */
x87_t atan_small(x87_t x) {
  int halvings = 0;
  while (x > 0.25) {
    x = x / (1.0 + x87_sqrt(1.0 + x * x));
    halvings++;
  }
  x87_t x2 = x * x;
  x87_t term = x, sum = x;
  for (int i = 3; i < 60; i += 2) {
    term *= -x2;
    sum += term / (x87_t)i;
  }
  while (halvings--) sum *= 2.0;
  return sum;
}

/* Stable entry points used by the host C library shim (runtime/host_libc.c). */
double srec_sqrt_impl(double v) { return (double)x87_sqrt((x87_t)v); }
double srec_sin_impl(double v) { return (double)x87_sin((x87_t)v); }
double srec_cos_impl(double v) { return (double)x87_cos((x87_t)v); }
double srec_log_impl(double v) { return log_t((x87_t)v); }
double srec_exp_impl(double v) { return exp_t((x87_t)v); }
