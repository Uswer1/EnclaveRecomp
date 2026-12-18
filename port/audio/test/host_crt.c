/* host_crt.c -- mini CRT for the freestanding Windows host tests.
 *
 * Compiled with -ffreestanding -fno-builtin so the string functions below
 * cannot be turned into calls to themselves.  Everything that needs real
 * arithmetic (sqrt/pow/floor/ldexp) or the heap comes from ucrtbase.dll, which
 * the link step pulls in through ucrt.lib.
 */
#include "audio_platform.h"

#include "host_crt.h"
#include "audio_platform.h"

/* MSVC ABI: a TU that uses floating point must define _fltused */
int _fltused = 1;

#define GENERIC_WRITE 0x40000000u
#define CREATE_ALWAYS 2
#define OPEN_EXISTING 3
#define FILE_BEGIN 0
#define STD_OUTPUT_HANDLE ((unsigned)-11)

APICALL void *__stdcall GetStdHandle(unsigned);
APICALL void __stdcall ExitProcess(unsigned);
APICALL unsigned __stdcall GetLastError(void);
APICALL int __stdcall CreateDirectoryA(const char *, void *);
APICALL unsigned __stdcall GetFileAttributesA(const char *);

/* ---------------------------------------------------------------------- */
/* string / memory primitives                                             */
/* ---------------------------------------------------------------------- */
void *memcpy(void *dst, const void *src, size_t n) {
  unsigned char *d = (unsigned char *)dst;
  const unsigned char *s = (const unsigned char *)src;
  while (n--) *d++ = *s++;
  return dst;
}

void *memmove(void *dst, const void *src, size_t n) {
  unsigned char *d = (unsigned char *)dst;
  const unsigned char *s = (const unsigned char *)src;
  if (d < s) {
    while (n--) *d++ = *s++;
  } else {
    d += n;
    s += n;
    while (n--) *--d = *--s;
  }
  return dst;
}

void *memset(void *dst, int c, size_t n) {
  unsigned char *d = (unsigned char *)dst;
  while (n--) *d++ = (unsigned char)c;
  return dst;
}

int memcmp(const void *a, const void *b, size_t n) {
  const unsigned char *x = (const unsigned char *)a;
  const unsigned char *y = (const unsigned char *)b;
  while (n--) {
    if (*x != *y) return (int)*x - (int)*y;
    x++;
    y++;
  }
  return 0;
}

size_t strlen(const char *s) {
  size_t n = 0;
  while (s[n]) n++;
  return n;
}

int strcmp(const char *a, const char *b) {
  while (*a && *a == *b) { a++; b++; }
  return (int)(unsigned char)*a - (int)(unsigned char)*b;
}

int strncmp(const char *a, const char *b, size_t n) {
  while (n && *a && *a == *b) { a++; b++; n--; }
  if (!n) return 0;
  return (int)(unsigned char)*a - (int)(unsigned char)*b;
}

char *strcpy(char *d, const char *s) {
  char *r = d;
  while ((*d++ = *s++)) {}
  return r;
}

char *strncpy(char *d, const char *s, size_t n) {
  char *r = d;
  while (n && (*d = *s)) { d++; s++; n--; }
  while (n--) *d++ = 0;
  return r;
}

char *strchr(const char *s, int c) {
  while (*s) {
    if (*s == (char)c) return (char *)s;
    s++;
  }
  return c ? (char *)0 : (char *)s;
}

/* ---------------------------------------------------------------------- */
/* console                                                                */
/* ---------------------------------------------------------------------- */
void host_console_write(const char *s, unsigned n) {
  static void *out;
  unsigned wrote = 0;
  if (!out) out = GetStdHandle(STD_OUTPUT_HANDLE);
  if (n) WriteFile(out, s, n, &wrote, 0);
}

int host_vprintf(const char *fmt, __builtin_va_list ap) {
  char buf[2048];
  int n = audio_vformat(buf, sizeof buf, fmt, ap);
  if (n > 0) host_console_write(buf, (unsigned)n);
  return n;
}

int host_printf(const char *fmt, ...) {
  __builtin_va_list ap;
  int n;
  __builtin_va_start(ap, fmt);
  n = host_vprintf(fmt, ap);
  __builtin_va_end(ap);
  return n;
}

void host_panic(const char *expr, const char *file, int line) {
  host_printf("\nASSERTION FAILED: %s at %s:%d\n", expr ? expr : "?",
              file ? file : "?", line);
  ExitProcess(3);
}

/* ---------------------------------------------------------------------- */
/* files                                                                  */
/* ---------------------------------------------------------------------- */
int host_write_file(const char *path, const void *data, unsigned size) {
  void *h = CreateFileA(path, GENERIC_WRITE, 0, 0, CREATE_ALWAYS, 0, 0);
  unsigned wrote = 0;
  if (h == AP_INVALID_HANDLE || !h) {
    host_printf("  (cannot create '%s', GetLastError=%u)\n", path,
                GetLastError());
    return 0;
  }
  if (size && !WriteFile(h, data, size, &wrote, 0)) {
    CloseHandle(h);
    return 0;
  }
  CloseHandle(h);
  return wrote == size;
}

int host_read_file(const char *path, void *buf, unsigned cap, unsigned *got) {
  void *h = CreateFileA(path, 0x80000000u, 1u, 0, OPEN_EXISTING, 0, 0);
  unsigned read = 0;
  if (got) *got = 0;
  if (h == AP_INVALID_HANDLE || !h) return 0;
  if (!ReadFile(h, buf, cap, &read, 0)) {
    CloseHandle(h);
    return 0;
  }
  CloseHandle(h);
  if (got) *got = read;
  return 1;
}

int host_file_exists(const char *path) {
  unsigned a = GetFileAttributesA(path);
  return a != 0xFFFFFFFFu;
}

int host_mkdir(const char *path) {
  if (host_file_exists(path)) return 1;
  return CreateDirectoryA(path, 0) != 0;
}

/* ---------------------------------------------------------------------- */
/* time                                                                   */
/* ---------------------------------------------------------------------- */
uint64_t host_now_ms(void) { return audio_time_ms(); }
void host_sleep_ms(unsigned ms) { audio_sleep_ms(ms); }

/* ---------------------------------------------------------------------- */
/* command line                                                           */
/* ---------------------------------------------------------------------- */
APICALL const char *__stdcall GetCommandLineA(void);

const char *host_argv1(void) {
  static char buf[512];
  const char *p = GetCommandLineA();
  unsigned n = 0;
  if (!p) return (const char *)0;
  /* skip argv[0] (quoted or not) */
  if (*p == '"') {
    p++;
    while (*p && *p != '"') p++;
    if (*p == '"') p++;
  } else {
    while (*p && *p != ' ' && *p != '\t') p++;
  }
  while (*p == ' ' || *p == '\t') p++;
  if (!*p) return (const char *)0;
  if (*p == '"') {
    p++;
    while (*p && *p != '"' && n + 1 < sizeof buf) buf[n++] = *p++;
  } else {
    while (*p && *p != ' ' && *p != '\t' && n + 1 < sizeof buf) buf[n++] = *p++;
  }
  buf[n] = 0;
  return n ? buf : (const char *)0;
}

/* ---------------------------------------------------------------------- */
/* entry point                                                            */
/* ---------------------------------------------------------------------- */
void mainCRTStartup(void) { ExitProcess((unsigned)enclave_test_main()); }
