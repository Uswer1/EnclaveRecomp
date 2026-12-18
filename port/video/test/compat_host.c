/* compat_host.c -- the tiny freestanding runtime the Windows host test needs.
 *
 * The port's host tests are linked as freestanding PE images (entry point
 * mainCRTStartup, kernel32 imports only) by the NDK clang/ld.lld pair; see
 * port/gles/test/build_test.py and port/win32/src/maketest.py for the same
 * recipe.  This file supplies exactly the pieces bink_player.c and stb_image
 * expect: an allocator, the libc string functions, a command line, stdout and
 * a file writer for the PNG dump.
 *
 * Build this translation unit with -fno-builtin so the memcpy/memset below are
 * not compiled into calls to themselves.
 */
#include <stdint.h>
#include <stddef.h>

#define HOSTAPI __declspec(dllimport)

HOSTAPI void *__stdcall CreateFileA(const char *, unsigned, unsigned, void *,
                                   unsigned, unsigned, void *);
HOSTAPI int __stdcall WriteFile(void *, const void *, unsigned, unsigned *, void *);
HOSTAPI int __stdcall CloseHandle(void *);
HOSTAPI void *__stdcall GetStdHandle(unsigned);
HOSTAPI void __stdcall ExitProcess(unsigned);
HOSTAPI char *__stdcall GetCommandLineA(void);
HOSTAPI void *__stdcall VirtualAlloc(void *, size_t, unsigned, unsigned);
HOSTAPI int __stdcall VirtualFree(void *, size_t, unsigned);

#define GENERIC_WRITE_ 0x40000000u
#define CREATE_ALWAYS_ 2u
#define FILE_ATTR_NORMAL 0x80u
#define STD_OUTPUT_HANDLE_ ((unsigned)-11)

extern int main(int argc, char **argv);

/* MSVC x64 ABI marker: emitted by any translation unit that uses floating
 * point and looked for by the linker; this build has no CRT to define it. */
int _fltused = 1;

/* ----------------------------------------------------------- allocation --- */
#define MEM_COMMIT_RESERVE 0x3000u
#define PAGE_READWRITE_ 4u
#define MEM_RELEASE_ 0x8000u

void *malloc(size_t n) {
  unsigned char *p;
  if (n == 0) n = 1;
  p = (unsigned char *)VirtualAlloc(0, n + 16, MEM_COMMIT_RESERVE, PAGE_READWRITE_);
  if (!p) return 0;
  *(size_t *)p = n;
  return p + 16;
}

void free(void *v) {
  if (!v) return;
  VirtualFree((unsigned char *)v - 16, 0, MEM_RELEASE_);
}

void *calloc(size_t n, size_t size) {
  size_t total = n * size;
  void *p = malloc(total);
  unsigned char *b = (unsigned char *)p;
  if (!p) return 0;
  for (size_t i = 0; i < total; i++) b[i] = 0;
  return p;
}

void *realloc(void *old, size_t n) {
  void *p;
  size_t have;
  if (!old) return malloc(n);
  have = *(size_t *)((unsigned char *)old - 16);
  if (n <= have) return old;
  p = malloc(n);
  if (!p) return 0;
  for (size_t i = 0; i < have; i++) ((unsigned char *)p)[i] =
      ((unsigned char *)old)[i];
  free(old);
  return p;
}

/* -------------------------------------------------------------- strings --- */
void *memcpy(void *dst, const void *src, size_t n) {
  unsigned char *d = (unsigned char *)dst;
  const unsigned char *s = (const unsigned char *)src;
  for (size_t i = 0; i < n; i++) d[i] = s[i];
  return dst;
}

void *memmove(void *dst, const void *src, size_t n) {
  unsigned char *d = (unsigned char *)dst;
  const unsigned char *s = (const unsigned char *)src;
  if (d < s) { for (size_t i = 0; i < n; i++) d[i] = s[i]; }
  else { for (size_t i = n; i > 0; i--) d[i - 1] = s[i - 1]; }
  return dst;
}

void *memset(void *dst, int c, size_t n) {
  unsigned char *d = (unsigned char *)dst;
  for (size_t i = 0; i < n; i++) d[i] = (unsigned char)c;
  return dst;
}

int memcmp(const void *a, const void *b, size_t n) {
  const unsigned char *x = (const unsigned char *)a, *y = (const unsigned char *)b;
  for (size_t i = 0; i < n; i++) if (x[i] != y[i]) return x[i] < y[i] ? -1 : 1;
  return 0;
}

size_t strlen(const char *s) { size_t n = 0; while (s[n]) n++; return n; }

int strcmp(const char *a, const char *b) {
  while (*a && *a == *b) { a++; b++; }
  return (unsigned char)*a - (unsigned char)*b;
}

int strncmp(const char *a, const char *b, size_t n) {
  for (size_t i = 0; i < n; i++) {
    if (a[i] != b[i] || !a[i]) return (unsigned char)a[i] - (unsigned char)b[i];
  }
  return 0;
}

/* ------------------------------------------------------------- I/O -------- */
int host_write_file(const char *path, const void *data, unsigned len) {
  void *h = CreateFileA(path, GENERIC_WRITE_, 0, 0, CREATE_ALWAYS_,
                        FILE_ATTR_NORMAL, 0);
  unsigned wrote = 0;
  int ok;
  if (!h || h == (void *)(intptr_t)-1) return 0;
  ok = WriteFile(h, data, len, &wrote, 0) && wrote == len;
  CloseHandle(h);
  return ok;
}

void host_print(const char *s) {
  unsigned wrote = 0;
  void *h = GetStdHandle(STD_OUTPUT_HANDLE_);
  unsigned n = 0;
  while (s[n]) n++;
  WriteFile(h, s, n, &wrote, 0);
}

/* ------------------------------------------------------ process entry ----- */
static char *g_argv[32];
static int g_argc;

static void parse_cmdline(void) {
  char *p = GetCommandLineA();
  int quoted = 0;
  g_argc = 0;
  while (*p && g_argc < 32) {
    while (*p == ' ' || *p == '\t') p++;
    if (!*p) break;
    if (*p == '"') { quoted = 1; p++; }
    g_argv[g_argc++] = p;
    while (*p) {
      if (quoted) { if (*p == '"') { *p = 0; p++; break; } }
      else if (*p == ' ' || *p == '\t') { *p = 0; p++; break; }
      p++;
    }
    quoted = 0;
  }
}

void mainCRTStartup(void) {
  int rc;
  parse_cmdline();
  rc = main(g_argc, g_argv);
  ExitProcess((unsigned)rc);
}
