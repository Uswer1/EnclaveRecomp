/* Freestanding C library for the recompiler host harness / Android runtime.
 * No CRT: the same generated code links into a DLL on Windows-on-ARM and into
 * libEnclave.so on Android. */
#include <stddef.h>
#include <stdint.h>
#include <stdarg.h>

#define HEAP_SIZE (768u * 1024u * 1024u)
static uint8_t *g_heap;
static size_t g_heap_used;

extern void *srec_os_alloc(size_t size); /* returns zeroed memory */
void *srec_alloc(size_t n) {
  n = (n + 15u) & ~(size_t)15u;
  if (g_heap == 0) {
    g_heap = (uint8_t *)srec_os_alloc(HEAP_SIZE);
    if (g_heap == 0) return 0;
    g_heap_used = 0;
  }
  if (g_heap_used + n > HEAP_SIZE) return 0;
  void *p = g_heap + g_heap_used;
  g_heap_used += n;
  return p;
}

#ifndef SREC_EXTERNAL_LIBC
/* When the Win32 shim already provides these (it does), the build defines
 * SREC_EXTERNAL_LIBC and this duplicate block is skipped. */
void *memcpy(void *dst, const void *src, size_t n) {
  uint8_t *d = (uint8_t *)dst; const uint8_t *s = (const uint8_t *)src;
  while (n--) *d++ = *s++; return dst;
}
void *memmove(void *dst, const void *src, size_t n) {
  uint8_t *d = (uint8_t *)dst; const uint8_t *s = (const uint8_t *)src;
  if (d < s) { while (n--) *d++ = *s++; }
  else { d += n; s += n; while (n--) *--d = *--s; }
  return dst;
}
void *memset(void *dst, int c, size_t n) {
  uint8_t *d = (uint8_t *)dst; while (n--) *d++ = (uint8_t)c; return dst;
}
int memcmp(const void *a, const void *b, size_t n) {
  const uint8_t *x = (const uint8_t *)a, *y = (const uint8_t *)b;
  while (n--) { if (*x != *y) return (int)*x - (int)*y; x++; y++; }
  return 0;
}
size_t strlen(const char *s) { size_t n = 0; while (s[n]) n++; return n; }
int strcmp(const char *a, const char *b) {
  while (*a && *a == *b) { a++; b++; } return (int)(uint8_t)*a - (int)(uint8_t)*b;
}
int strncmp(const char *a, const char *b, size_t n) {
  while (n && *a && *a == *b) { a++; b++; n--; }
  return n ? (int)(uint8_t)*a - (int)(uint8_t)*b : 0;
}
char *strncpy(char *d, const char *s, size_t n) {
  size_t i = 0; for (; i < n && s[i]; i++) d[i] = s[i];
  for (; i < n; i++) d[i] = 0; return d;
}
char *strcpy(char *d, const char *s) { char *r = d; while ((*d++ = *s++)) {} return r; }
#endif /* SREC_EXTERNAL_LIBC */

/* --------------------------------------------------------------------- log */
/* TEMPORARY load-phase measurement (SREC_QUIET_LOAD=1, set in host_main.c).
 * The level load prints ~25 lines per rendered frame (37% `ds:` method traces,
 * 22% file-I/O lines); if the log writer itself is what makes the load take
 * ~0.9 s/frame this switch proves it by silencing only the high-frequency
 * chatter.  Progress/census lines (frames=, gl-census, sco-counts, psample,
 * samples, errors that do not match a prefix) still print. */
int srec_quiet_load;
/* TEMPORARY: WDataRes_Models/ReadModel name path tracing (SREC_WARNDBG=1). */
int srec_warndbg;
/* TEMPORARY: world-activation hunt probe (SREC_ACTDBG=1). */
int srec_actdbg;
/* TEMPORARY: world-activation sufficiency experiment (SREC_ACT_SPAWN). */
int srec_act_spawn;
/* TEMPORARY: decoded-update-count proof switch (SREC_ACT_CNT=1). */
int srec_act_cnt;
/* Per-block diagnostic probes in srec_dispatch (trail/psample/waitloop/GUI-slot
 * scans and the other pc-indexed probe chains).  -1 = decide at first dispatch
 * from the probe switches (srec_quiet_load and friends), so the host diagnostic
 * runs keep them and a release device run skips the whole block; 0/1 forces.
 * The functional hooks (console-inject, cg-menu-fix, start-fix) are NOT behind
 * this switch. */
int srec_hot_probes = -1;
/* TEMPORARY: per-frame scene-pass driver (SREC_SCENE_TICK=1). */
int srec_scene_tick = 1;   /* default ON for device builds; SREC_SCENE_TICK=0 disables */
int srec_bink_pump;        /* SREC_BINK_PUMP=1: drive the engine video update per frame */
int srec_state4;           /* SREC_STATE4=1: inject the synthetic scene state-4 transition (OFF by default: it faults) */

static int srec_prefixed(const char *a, const char *b) {
  while (*b) { if (*a++ != *b++) return 0; }
  return 1;
}

static int srec_quiet_skip(const char *fmt) {
  static const char *const skip[] = {
    "surface ", "flip site", "lookup progress", "t0-sample", "waitloop",
    "bink shim: copy checksum", "bink shim: copy checksum #"
  };
  unsigned i;
  for (i = 0; i < sizeof skip / sizeof skip[0]; i++)
    if (srec_prefixed(fmt, skip[i])) return 1;
  return 0;
}

void srec_os_write(const char *s, size_t n);
void srec_logf(const char *fmt, ...) {
  char buf[1024];
  size_t o = 0;
  va_list ap;
  if (srec_quiet_load && srec_quiet_skip(fmt)) return;
  va_start(ap, fmt);
  for (const char *p = fmt; *p && o + 40 < sizeof buf; p++) {
    if (*p != '%') { buf[o++] = *p; continue; }
    p++;
    int zero = 0, width = 0, longs = 0;
    /* flags: '-' (left justify), '+'/' ' (sign), '#' -- accepted and ignored */
    while (*p == '-' || *p == '+' || *p == ' ' || *p == '#') p++;
    while (*p == '0') { zero = 1; p++; }
    while (*p >= '0' && *p <= '9') { width = width * 10 + (*p++ - '0'); }
    if (*p == '.') {                       /* precision: consumed, not applied */
      p++;
      while (*p >= '0' && *p <= '9') p++;
    }
    while (*p == 'l') { longs++; p++; }
    (void)zero; (void)width;
    char t[48];
    int k = 0, neg = 0;
    switch (*p) {
      case 'd': case 'i': {
        long v = longs ? va_arg(ap, long) : (long)va_arg(ap, int);
        unsigned long u;
        if (v < 0) { neg = 1; u = (unsigned long)(-v); } else u = (unsigned long)v;
        do { t[k++] = (char)('0' + (int)(u % 10)); u /= 10; } while (u && k < 40);
        break;
      }
      case 'u': {
        unsigned long u = longs ? va_arg(ap, unsigned long)
                                : (unsigned long)va_arg(ap, unsigned);
        do { t[k++] = (char)('0' + (int)(u % 10)); u /= 10; } while (u && k < 40);
        break;
      }
      case 'x': case 'X': {
        const char *dig = (*p == 'X') ? "0123456789ABCDEF" : "0123456789abcdef";
        unsigned long u = longs ? va_arg(ap, unsigned long)
                                : (unsigned long)va_arg(ap, unsigned);
        do { t[k++] = dig[u & 15]; u >>= 4; } while (u && k < 40);
        if (zero) break;                      /* %08x handled below */
        if (o + 2 < sizeof buf) { buf[o++] = '0'; buf[o++] = 'x'; }
        break;
      }
      case 'p': {
        unsigned long u = (unsigned long)(size_t)va_arg(ap, void *);
        do { t[k++] = "0123456789abcdef"[u & 15]; u >>= 4; } while (u && k < 32);
        while (k < 8) t[k++] = '0';
        if (o + 2 < sizeof buf) { buf[o++] = '0'; buf[o++] = 'x'; }
        zero = 1; width = k;                  /* already zero-padded */
        break;
      }
      case 'c': t[k++] = (char)va_arg(ap, int); break;
      case 's': {
        const char *sv = va_arg(ap, const char *);
        while (sv && *sv && o + 1 < sizeof buf) buf[o++] = *sv++;
        continue;
      }
      case '%': if (o + 1 < sizeof buf) buf[o++] = '%'; continue;
      case 0: p--; continue;
      default: if (o + 1 < sizeof buf) buf[o++] = '?'; continue;
    }
    /* width / zero padding */
    int total = k + neg;
    while (width > total && o + 1 < sizeof buf) {
      buf[o++] = zero ? '0' : ' ';
      width--;
    }
    if (neg && o + 1 < sizeof buf) buf[o++] = '-';
    while (k > 0 && o + 1 < sizeof buf) buf[o++] = t[--k];
  }
  va_end(ap);
  /* the Android sink expects a C string, so terminate before handing it out */
  if (o + 1 >= sizeof buf) o = sizeof buf - 1;
  buf[o] = 0;
  srec_os_write(buf, o);
}

/* MSVC runtime marker required whenever floating point is used */
int _fltused = 0x9875;
