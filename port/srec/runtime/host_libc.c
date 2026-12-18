/* Host-build C library pieces for the optional layers (audio, COM, GLES).
 *
 * The runtime itself is freestanding: `mini.c` provides memcpy/memset/logging and
 * `os_port.c` (Win32 shim) provides the same primitives for its own tests.  The
 * optional layers additionally want malloc/snprintf/strtol; those live here so
 * nothing is defined twice.
 *
 * This file is only compiled into the Windows host harness.  On Android the
 * platform libc provides all of it.
 */
#include <stddef.h>
#include <stdint.h>
#include <stdarg.h>

void *srec_os_alloc(size_t n);
void srec_os_write(const char *s, size_t n);

/* ---- allocator ---------------------------------------------------------- */
void *malloc(size_t n) { return srec_os_alloc(n); }
void *calloc(size_t n, size_t size) {
  size_t total = n * size;
  unsigned char *p = (unsigned char *)srec_os_alloc(total);
  if (p) for (size_t i = 0; i < total; i++) p[i] = 0;
  return p;
}
void free(void *p) { (void)p; }            /* arena: no individual free */
void *realloc(void *p, size_t n) {
  (void)p;
  return srec_os_alloc(n);                 /* contents are re-initialised */
}

static int fmt_uint(char *dst, size_t cap, unsigned v, int base, int upper) {
  char tmp[32];
  int n = 0;
  const char *digits = upper ? "0123456789ABCDEF" : "0123456789abcdef";
  if (v == 0) tmp[n++] = '0';
  while (v) { tmp[n++] = digits[v % (unsigned)base]; v /= (unsigned)base; }
  int out = 0;
  while (n > 0 && (size_t)out + 1 < cap) dst[out++] = tmp[--n];
  return out;
}

/* ---- minimal printf ----------------------------------------------------- */
int vsnprintf(char *dst, size_t cap, const char *fmt, va_list ap) {
  size_t o = 0;
  for (const char *p = fmt; *p; p++) {
    if (*p != '%') {
      if (o + 1 < cap) dst[o] = *p;
      o++;
      continue;
    }
    p++;
    int longarg = 0;
    while (*p == 'l' || *p == 'h') { if (*p == 'l') longarg++; p++; }
    char buf[64];
    int n = 0;
    switch (*p) {
      case 'd': case 'i': {
        long v = longarg ? va_arg(ap, long) : (long)va_arg(ap, int);
        if (v < 0) { if (o + 1 < cap) dst[o] = '-'; o++; v = -v; }
        n = fmt_uint(buf, sizeof buf, (unsigned)v, 10, 0);
        break;
      }
      case 'u': n = fmt_uint(buf, sizeof buf,
                             (unsigned)(longarg ? va_arg(ap, unsigned long)
                                               : va_arg(ap, unsigned)), 10, 0); break;
      case 'x': n = fmt_uint(buf, sizeof buf,
                             (unsigned)(longarg ? va_arg(ap, unsigned long)
                                               : va_arg(ap, unsigned)), 16, 0); break;
      case 'X': n = fmt_uint(buf, sizeof buf,
                             (unsigned)(longarg ? va_arg(ap, unsigned long)
                                               : va_arg(ap, unsigned)), 16, 1); break;
      case 'p': {
        unsigned long v = (unsigned long)(uintptr_t)va_arg(ap, void *);
        if (o + 2 < cap) { dst[o] = '0'; dst[o + 1] = 'x'; }
        o += 2;
        n = fmt_uint(buf, sizeof buf, (unsigned)v, 16, 0);
        break;
      }
      case 'c': buf[0] = (char)va_arg(ap, int); n = 1; break;
      case 's': {
        const char *sv = va_arg(ap, const char *);
        if (!sv) sv = "(null)";
        while (*sv) { if (o + 1 < cap) dst[o] = *sv; o++; sv++; }
        continue;
      }
      case '%': if (o + 1 < cap) dst[o] = '%'; o++; continue;
      default: if (o + 1 < cap) dst[o] = '?'; o++; continue;
    }
    for (int i = 0; i < n; i++) { if (o + 1 < cap) dst[o] = buf[i]; o++; }
  }
  if (cap) dst[o < cap ? o : cap - 1] = 0;
  return (int)o;
}

int snprintf(char *dst, size_t cap, const char *fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  int n = vsnprintf(dst, cap, fmt, ap);
  va_end(ap);
  return n;
}

int vsprintf(char *dst, const char *fmt, va_list ap) {
  return vsnprintf(dst, (size_t)-1, fmt, ap);
}

int sprintf(char *dst, const char *fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  int n = vsnprintf(dst, (size_t)-1, fmt, ap);
  va_end(ap);
  return n;
}

int printf(const char *fmt, ...) {
  char buf[1024];
  va_list ap;
  va_start(ap, fmt);
  int n = vsnprintf(buf, sizeof buf, fmt, ap);
  va_end(ap);
  srec_os_write(buf, (size_t)n);
  return n;
}

int puts(const char *s) {
  size_t n = 0;
  while (s[n]) n++;
  srec_os_write(s, n);
  srec_os_write("\n", 1);
  return (int)n;
}

int putchar(int c) {
  char ch = (char)c;
  srec_os_write(&ch, 1);
  return c;
}

/* ---- string helpers ----------------------------------------------------- */
char *strchr(const char *s, int c) {
  while (*s) { if (*s == (char)c) return (char *)s; s++; }
  return c == 0 ? (char *)s : 0;
}

char *strrchr(const char *s, int c) {
  const char *last = 0;
  while (*s) { if (*s == (char)c) last = s; s++; }
  return c == 0 ? (char *)s : (char *)last;
}

char *strstr(const char *h, const char *n) {
  if (!*n) return (char *)h;
  for (; *h; h++) {
    const char *a = h, *b = n;
    while (*a && *b && *a == *b) { a++; b++; }
    if (!*b) return (char *)h;
  }
  return 0;
}

int atoi(const char *s) {
  int v = 0, neg = 0;
  while (*s == ' ') s++;
  if (*s == '-') { neg = 1; s++; }
  while (*s >= '0' && *s <= '9') v = v * 10 + (*s++ - '0');
  return neg ? -v : v;
}

long strtol(const char *s, char **end, int base) {
  long v = 0;
  int neg = 0;
  if (base == 0) base = 10;
  while (*s == ' ') s++;
  if (*s == '-') { neg = 1; s++; } else if (*s == '+') s++;
  if (base == 16 && s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) s += 2;
  while (1) {
    char c = *s;
    int d;
    if (c >= '0' && c <= '9') d = c - '0';
    else if (c >= 'a' && c <= 'z') d = c - 'a' + 10;
    else if (c >= 'A' && c <= 'Z') d = c - 'A' + 10;
    else break;
    if (d >= base) break;
    v = v * base + d;
    s++;
  }
  if (end) *end = (char *)s;
  return neg ? -v : v;
}

double strtod(const char *s, char **end) {
  double v = 0.0;
  int neg = 0, frac = 0;
  double scale = 1.0;
  while (*s == ' ') s++;
  if (*s == '-') { neg = 1; s++; } else if (*s == '+') s++;
  while (*s >= '0' && *s <= '9') { v = v * 10.0 + (*s++ - '0'); }
  if (*s == '.') {
    s++;
    while (*s >= '0' && *s <= '9') {
      scale *= 0.1;
      v += (*s++ - '0') * scale;
      frac = 1;
    }
  }
  (void)frac;
  if (end) *end = (char *)s;
  return neg ? -v : v;
}

int abs(int v) { return v < 0 ? -v : v; }

void qsort(void *base, size_t n, size_t size,
           int (*cmp)(const void *, const void *)) {
  unsigned char *b = (unsigned char *)base;
  unsigned char tmp[64];
  for (size_t i = 1; i < n; i++) {
    for (size_t j = i; j > 0; j--) {
      unsigned char *a = b + (j - 1) * size;
      unsigned char *c = b + j * size;
      if (cmp(a, c) <= 0) break;
      for (size_t k = 0; k < size && k < sizeof tmp; k++) { tmp[k] = a[k]; a[k] = c[k]; c[k] = tmp[k]; }
    }
  }
}


/* ---- math (no libm on this target) -------------------------------------- */
extern double x87_sqrt(double);
extern double x87_sin_of(double);
extern double x87_cos_of(double);
double srec_sqrt_impl(double v);
double srec_sin_impl(double v);
double srec_cos_impl(double v);
double srec_log_impl(double v);
double srec_exp_impl(double v);

double fabs(double v) { return v < 0 ? -v : v; }
double floor(double v) {
  double t = (double)(long long)v;
  return (v < 0 && t != v) ? t - 1.0 : t;
}
double ceil(double v) {
  double t = (double)(long long)v;
  return (v > 0 && t != v) ? t + 1.0 : t;
}
double sqrt(double v) { return srec_sqrt_impl(v); }
double sin(double v) { return srec_sin_impl(v); }
double cos(double v) { return srec_cos_impl(v); }
double log(double v) { return srec_log_impl(v); }
double log10(double v) { return srec_log_impl(v) * 0.43429448190325182; }
double exp(double v) { return srec_exp_impl(v); }
double pow(double b, double e) {
  if (b <= 0) return 0;
  return srec_exp_impl(e * srec_log_impl(b));
}
double ldexp(double v, int e) {
  double scale = 1.0, base = e < 0 ? 0.5 : 2.0;
  int k = e < 0 ? -e : e;
  while (k) { if (k & 1) scale *= base; base *= base; k >>= 1; }
  return v * scale;
}
double fmod(double a, double b) {
  if (b == 0) return 0;
  double q = (double)(long long)(a / b);
  return a - q * b;
}

/* ---- console hooks used by the audio layer's host path ------------------ */
void host_console_write(const char *s, unsigned n) {
  srec_os_write(s, (size_t)n);
}
void host_panic(const char *msg) {
  srec_os_write("PANIC: ", 7);
  if (msg) {
    size_t n = 0;
    while (msg[n]) n++;
    srec_os_write(msg, n);
  }
  srec_os_write("\n", 1);
  for (;;) {}
}


/* ---- MSVC stack probe (windows-x64 ABI) ---------------------------------
 * Called with the frame size in RAX.  Touches one byte per page so the OS grows
 * the stack, restoring every register afterwards.  Mirrors compiler-rt.
 *
 * Written as a plain .S-style basic asm block: `%` is an operand marker in
 * extended asm, so this file is compiled with -x assembler-with-cpp for this
 * function via the separate translation unit runtime/chkstk_x64.c.
 */

/* ---- PE static TLS -------------------------------------------------------
 * The harness is freestanding (no CRT), but thread-local variables (os_port.c's
 * os_thread_data, srec_core.c's srec_current_thread) need the symbols a C runtime
 * normally provides.  The Windows loader allocates this image's TLS block and
 * writes the module index into _tls_index; there is no dynamic TLS initialiser in
 * this program, so the two helper references are satisfied with no-ops.
 * Without these, build_fast.py cannot relink the harness at all: ld.lld reports
 * _tls_index, __tls_guard and __dyn_tls_on_demand_init as undefined.
 */
unsigned long _tls_index;
void __dyn_tls_on_demand_init(void) {}
int __tls_guard;
