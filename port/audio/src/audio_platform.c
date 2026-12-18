/* audio_platform.c -- OS/CRT layer for the audio subsystem.
 *
 * See audio_platform.h for the two supported configurations.  Everything in
 * this file is portable C11 except the two clearly marked platform blocks.
 */
#include "audio_platform.h"

int audio_log_level = AUDIO_LOG_INFO;

/* ====================================================================== */
/* The formatter                                                          */
/* ====================================================================== */
/* Deliberately self-contained: the freestanding Windows host build has no
 * vsnprintf, and the Android build must not allocate while logging. */

typedef struct out_sink {
  char *buf;
  unsigned cap;
  unsigned len;
} out_sink;

static void sk_putc(out_sink *s, char c) {
  if (s->len + 1 < s->cap) s->buf[s->len] = c;
  s->len++;
}
static void sk_pad(out_sink *s, char c, int n) {
  while (n-- > 0) sk_putc(s, c);
}
static void sk_str(out_sink *s, const char *str, int maxlen) {
  int n = 0;
  if (!str) str = "(null)";
  while (str[n] && (maxlen < 0 || n < maxlen)) { sk_putc(s, str[n]); n++; }
}

static int utoa_base(char *tmp, unsigned long long v, unsigned base,
                     int upper) {
  const char *digits = upper ? "0123456789ABCDEF" : "0123456789abcdef";
  int n = 0, i;
  if (v == 0) { tmp[0] = '0'; return 1; }
  while (v) { tmp[n++] = digits[v % base]; v /= base; }
  for (i = 0; i < n / 2; i++) {
    char t = tmp[i]; tmp[i] = tmp[n - 1 - i]; tmp[n - 1 - i] = t;
  }
  return n;
}

/* Fixed point %f: no floating point formatting support in the host build. */
static void sk_float(out_sink *s, double v, int width, int zero_pad,
                     int precision) {
  char tmp[64];
  int n = 0, i, neg = 0;
  long long ipart;
  double frac;
  unsigned long long fscale;

  if (precision < 0) precision = 6;
  if (precision > 9) precision = 9;

  if (v != v) { /* NaN */
    sk_pad(s, ' ', width - 3);
    sk_str(s, "nan", -1);
    return;
  }
  if (v > 1e18 || v < -1e18) {
    sk_pad(s, ' ', width - 3);
    sk_str(s, "inf", -1);
    return;
  }
  if (v < 0.0) { neg = 1; v = -v; }
  ipart = (long long)v;
  frac = v - (double)ipart;
  fscale = 1;
  for (i = 0; i < precision; i++) fscale *= 10;
  {
    unsigned long long fpart = (unsigned long long)(frac * (double)fscale + 0.5);
    if (fpart >= fscale) { fpart -= fscale; ipart += 1; }
    n = utoa_base(tmp, (unsigned long long)ipart, 10, 0);
    if (precision > 0) {
      char ftmp[16];
      int fn = utoa_base(ftmp, fpart, 10, 0);
      int pad = precision - fn;
      tmp[n++] = '.';
      while (pad-- > 0) tmp[n++] = '0';
      for (i = 0; i < fn; i++) tmp[n++] = ftmp[i];
    }
  }
  {
    int total = n + neg;
    if (!zero_pad) sk_pad(s, ' ', width - total);
    if (neg) sk_putc(s, '-');
    if (zero_pad) sk_pad(s, '0', width - total);
    for (i = 0; i < n; i++) sk_putc(s, tmp[i]);
  }
}

int audio_vformat(char *buf, unsigned cap, const char *fmt, va_list ap) {
  out_sink s;
  s.buf = buf;
  s.cap = cap;
  s.len = 0;
  if (cap == 0) return 0;

  while (*fmt) {
    int width = 0, zero = 0, left = 0, precision = -1, longcount = 0;
    char c = *fmt++;
    if (c != '%') { sk_putc(&s, c); continue; }
    if (*fmt == '%') { sk_putc(&s, '%'); fmt++; continue; }
    if (*fmt == '-') { left = 1; fmt++; }
    if (*fmt == '0') { zero = 1; fmt++; }
    while (*fmt >= '0' && *fmt <= '9') { width = width * 10 + (*fmt++ - '0'); }
    if (*fmt == '.') {
      fmt++;
      precision = 0;
      while (*fmt >= '0' && *fmt <= '9') {
        precision = precision * 10 + (*fmt++ - '0');
      }
    }
    while (*fmt == 'l') { longcount++; fmt++; }
    if (*fmt == 'z' || *fmt == 'h') { fmt++; }
    c = *fmt++;
    switch (c) {
      case 'd': case 'i': {
        long long v = (longcount >= 2) ? va_arg(ap, long long)
                                       : (long long)va_arg(ap, int);
        char tmp[32];
        int n, neg = 0;
        unsigned long long uv;
        if (v < 0) { neg = 1; uv = (unsigned long long)(-(v + 1)) + 1ull; }
        else uv = (unsigned long long)v;
        n = utoa_base(tmp, uv, 10, 0);
        if (!left) sk_pad(&s, zero ? '0' : ' ', width - n - neg);
        if (neg) sk_putc(&s, '-');
        { int i; for (i = 0; i < n; i++) sk_putc(&s, tmp[i]); }
        if (left) sk_pad(&s, ' ', width - n - neg);
        break;
      }
      case 'u': case 'x': case 'X': {
        unsigned long long v = (longcount >= 2)
            ? va_arg(ap, unsigned long long)
            : (unsigned long long)va_arg(ap, unsigned int);
        char tmp[32];
        int n = utoa_base(tmp, v, (c == 'u') ? 10 : 16, c == 'X');
        int i;
        if (!left) sk_pad(&s, zero ? '0' : ' ', width - n);
        for (i = 0; i < n; i++) sk_putc(&s, tmp[i]);
        if (left) sk_pad(&s, ' ', width - n);
        break;
      }
      case 'p': {
        unsigned long long v = (unsigned long long)(uintptr_t)va_arg(ap, void *);
        char tmp[32];
        int n, i;
        tmp[0] = '0'; tmp[1] = 'x';
        n = 2 + utoa_base(tmp + 2, v, 16, 0);
        if (!left) sk_pad(&s, ' ', width - n);
        for (i = 0; i < n; i++) sk_putc(&s, tmp[i]);
        if (left) sk_pad(&s, ' ', width - n);
        break;
      }
      case 'c': {
        char ch = (char)va_arg(ap, int);
        if (!left) sk_pad(&s, ' ', width - 1);
        sk_putc(&s, ch);
        if (left) sk_pad(&s, ' ', width - 1);
        break;
      }
      case 's': {
        const char *str = va_arg(ap, const char *);
        int n = 0;
        if (!str) str = "(null)";
        while (str[n]) n++;
        if (precision >= 0 && n > precision) n = precision;
        if (!left) sk_pad(&s, ' ', width - n);
        sk_str(&s, str, precision >= 0 ? precision : -1);
        if (left) sk_pad(&s, ' ', width - n);
        break;
      }
      case 'g':
      case 'f': {
        double v = va_arg(ap, double);
        double av = v < 0 ? -v : v;
        if (c == 'g') {
          if (av > 0.0 && (av < 1e-4 || av >= 1e6)) {
            /* %e-lite: mantissa + exponent */
            char tmp[48];
            int e = 0, n, i, neg = v < 0;
            double m = av;
            while (m >= 10.0) { m /= 10.0; e++; }
            while (m < 1.0 && m > 0.0) { m *= 10.0; e--; }
            {
              int ip = (int)m;
              int fp = (int)((m - (double)ip) * 100000.0 + 0.5);
              n = utoa_base(tmp, (unsigned long long)ip, 10, 0);
              if (fp) {
                char ft[16];
                int fn = utoa_base(ft, (unsigned long long)fp, 10, 0);
                int pad = 5 - fn;
                tmp[n++] = '.';
                while (pad-- > 0) tmp[n++] = '0';
                for (i = 0; i < fn; i++) tmp[n++] = ft[i];
              }
              tmp[n++] = 'e';
              if (e < 0) { tmp[n++] = '-'; e = -e; }
              else tmp[n++] = '+';
              n += utoa_base(tmp + n, (unsigned long long)e, 10, 0);
            }
            if (!left) sk_pad(&s, ' ', width - n - neg);
            if (neg) sk_putc(&s, '-');
            for (i = 0; i < n; i++) sk_putc(&s, tmp[i]);
            if (left) sk_pad(&s, ' ', width - n - neg);
          } else {
            sk_float(&s, v, width, zero, precision >= 0 ? precision : 6);
          }
        } else {
          sk_float(&s, v, width, zero, precision);
        }
        break;
      }
      case 0:
        fmt--;
        break;
      default:
        sk_putc(&s, '%');
        sk_putc(&s, c);
        break;
    }
  }
  buf[s.len < s.cap ? s.len : s.cap - 1] = 0;
  return (int)(s.len < s.cap ? s.len : s.cap - 1);
}

int audio_format(char *buf, unsigned cap, const char *fmt, ...) {
  va_list ap;
  int n;
  va_start(ap, fmt);
  n = audio_vformat(buf, cap, fmt, ap);
  va_end(ap);
  return n;
}

/* ====================================================================== */
/* Logging                                                                 */
/* ====================================================================== */
#if defined(ENCLAVE_AUDIO_HOST_BUILD)
/* filled in by test/host_crt.c */
void host_console_write(const char *s, unsigned n);
#else
#include <android/log.h>
#endif

void audio_vlogf(int level, const char *fmt, va_list ap) {
  char line[512];
  int n;
  if (level > audio_log_level) return;
  n = audio_vformat(line, sizeof line, fmt, ap);
  if (n < 0) return;
#if defined(ENCLAVE_AUDIO_HOST_BUILD)
  host_console_write(line, (unsigned)n);
#else
  __android_log_print(level == AUDIO_LOG_ERROR   ? ANDROID_LOG_ERROR
                      : level == AUDIO_LOG_WARN  ? ANDROID_LOG_WARN
                      : level == AUDIO_LOG_INFO  ? ANDROID_LOG_INFO
                                                 : ANDROID_LOG_DEBUG,
                      "enclave-audio", "%s", line);
#endif
}

void audio_logf(int level, const char *fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  audio_vlogf(level, fmt, ap);
  va_end(ap);
}

/* ====================================================================== */
/* Windows host build                                                     */
/* ====================================================================== */
#if defined(ENCLAVE_AUDIO_HOST_BUILD)

#define GENERIC_READ 0x80000000u
#define FILE_SHARE_READ 0x00000001u
#define OPEN_EXISTING 3
#define FILE_BEGIN 0
#define INFINITE_WAIT 0xFFFFFFFFu

int af_open(const char *path, audio_file *f) {
  void *h;
  f->ok = 0;
  f->size = 0;
  f->h = AP_INVALID_HANDLE;
  h = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ, 0, OPEN_EXISTING, 0, 0);
  if (h == AP_INVALID_HANDLE || h == 0) {
    audio_logf(AUDIO_LOG_ERROR, "af_open: cannot open '%s'\n", path);
    return 0;
  }
  {
    unsigned lo = GetFileSize(h, 0);
    f->size = (uint64_t)lo;
  }
  f->h = h;
  f->ok = 1;
  return 1;
}

int af_read_at(audio_file *f, uint64_t off, void *dst, uint32_t n,
               uint32_t *got) {
  unsigned read = 0;
  if (got) *got = 0;
  if (!f->ok) return 0;
  if (off > f->size) return 0;
  if (off + n > f->size) n = (uint32_t)(f->size - off);
  if (!SetFilePointerEx(f->h, (long long)off, 0, FILE_BEGIN)) return 0;
  if (!ReadFile(f->h, dst, n, &read, 0)) return 0;
  if (got) *got = read;
  return read == n;
}

void af_close(audio_file *f) {
  if (f->ok && f->h != AP_INVALID_HANDLE && f->h) CloseHandle(f->h);
  f->h = AP_INVALID_HANDLE;
  f->ok = 0;
}

uint64_t audio_time_ms(void) { return (uint64_t)GetTickCount64(); }
uint64_t audio_time_us(void) { return (uint64_t)GetTickCount64() * 1000ull; }
void audio_sleep_ms(unsigned ms) { Sleep(ms); }
void audio_yield(void) { Sleep(0); }
void audio_thread_set_audio_priority(void) {}

typedef struct host_thread_boot {
  void (*fn)(void *);
  void *arg;
} host_thread_boot;

static unsigned __stdcall host_thread_trampoline(void *p) {
  host_thread_boot b = *(host_thread_boot *)p;
  free(p);
  b.fn(b.arg);
  return 0;
}

int audio_thread_start(audio_thread *out, void (*fn)(void *), void *arg,
                       const char *name) {
  host_thread_boot *b = (host_thread_boot *)malloc(sizeof *b);
  unsigned tid = 0;
  (void)name;
  if (!b) return -1;
  b->fn = fn;
  b->arg = arg;
  out->h = CreateThread(0, 0, host_thread_trampoline, b, 0, &tid);
  if (!out->h) {
    free(b);
    return -1;
  }
  return 0;
}

void audio_thread_join(audio_thread *t) {
  if (t->h && t->h != AP_INVALID_HANDLE) {
    WaitForSingleObject(t->h, INFINITE_WAIT);
    CloseHandle(t->h);
    t->h = 0;
  }
}

/* one global critical section is enough for the host test */
void audio_mutex_init(audio_mutex *m) { m->h = 0; }
void audio_mutex_lock(audio_mutex *m) { (void)m; }
void audio_mutex_unlock(audio_mutex *m) { (void)m; }
void audio_mutex_destroy(audio_mutex *m) { (void)m; }

#else  /* ================================================================= */
/* POSIX / Android                                                         */
/* ====================================================================== */

int af_open(const char *path, audio_file *f) {
  int fd;
  f->ok = 0;
  f->size = 0;
  f->fd = -1;
  fd = open(path, O_RDONLY | O_CLOEXEC);
  if (fd < 0) {
    audio_logf(AUDIO_LOG_ERROR, "af_open: cannot open '%s'\n", path);
    return 0;
  }
  {
    /* lseek(fd, 0, SEEK_END) avoids needing fstat; the banks are regular
     * files on the app's external files dir. */
    off_t end = lseek(fd, 0, SEEK_END);
    if (end < 0) {
      close(fd);
      return 0;
    }
    f->size = (uint64_t)end;
  }
  f->fd = fd;
  f->ok = 1;
  return 1;
}

int af_read_at(audio_file *f, uint64_t off, void *dst, uint32_t n,
               uint32_t *got) {
  uint32_t done = 0;
  if (got) *got = 0;
  if (!f->ok) return 0;
  if (off > f->size) return 0;
  if (off + n > f->size) n = (uint32_t)(f->size - off);
  while (done < n) {
    ssize_t r = pread(f->fd, (char *)dst + done, n - done,
                      (off_t)(off + done));
    if (r <= 0) break;
    done += (uint32_t)r;
  }
  if (got) *got = done;
  return done == n;
}

void af_close(audio_file *f) {
  if (f->ok && f->fd >= 0) close(f->fd);
  f->fd = -1;
  f->ok = 0;
}

uint64_t audio_time_ms(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (uint64_t)ts.tv_sec * 1000ull + (uint64_t)(ts.tv_nsec / 1000000);
}

uint64_t audio_time_us(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (uint64_t)ts.tv_sec * 1000000ull + (uint64_t)(ts.tv_nsec / 1000);
}

void audio_sleep_ms(unsigned ms) {
  struct timespec ts;
  ts.tv_sec = (time_t)(ms / 1000);
  ts.tv_nsec = (long)(ms % 1000) * 1000000L;
  nanosleep(&ts, 0);
}

void audio_yield(void) { sched_yield(); }

void audio_thread_set_audio_priority(void) {
  /* THREAD_PRIORITY_AUDIO == -16 on Android/Linux.  Best effort: the scheduler
   * may refuse (unprivileged apps cannot always lower their nice value), and
   * that is not fatal. */
  setpriority(PRIO_PROCESS, 0, -16);
}

typedef struct posix_thread_boot {
  void (*fn)(void *);
  void *arg;
} posix_thread_boot;

static void *posix_thread_trampoline(void *p) {
  posix_thread_boot b = *(posix_thread_boot *)p;
  free(p);
  b.fn(b.arg);
  return 0;
}

int audio_thread_start(audio_thread *out, void (*fn)(void *), void *arg,
                       const char *name) {
  posix_thread_boot *b = (posix_thread_boot *)malloc(sizeof *b);
  int rc;
  out->valid = 0;
  if (!b) return -1;
  b->fn = fn;
  b->arg = arg;
  rc = pthread_create(&out->t, 0, posix_thread_trampoline, b);
  if (rc != 0) {
    free(b);
    return -1;
  }
  out->valid = 1;
#if defined(__ANDROID__)
  if (name) pthread_setname_np(out->t, name);
#else
  (void)name;
#endif
  return 0;
}

void audio_thread_join(audio_thread *t) {
  if (t->valid) {
    pthread_join(t->t, 0);
    t->valid = 0;
  }
}

void audio_mutex_init(audio_mutex *m) { pthread_mutex_init(&m->m, 0); }
void audio_mutex_lock(audio_mutex *m) { pthread_mutex_lock(&m->m); }
void audio_mutex_unlock(audio_mutex *m) { pthread_mutex_unlock(&m->m); }
void audio_mutex_destroy(audio_mutex *m) { pthread_mutex_destroy(&m->m); }

#endif
