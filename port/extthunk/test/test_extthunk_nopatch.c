/* test_extthunk_nopatch.c -- the "patch not applied" build.
 *
 * Same extthunk.c, but compiled against the *unpatched* srec.h, where
 * SREC_EXT_THUNK_HOOKS does not exist.  In that configuration the allocator
 * must refuse to hand out addresses (a guest address nothing can dispatch is
 * worse than no address at all) and say why, once.
 *
 * This binary is what proves the two failure modes are loud rather than silent:
 * the build itself still links, and the first registration logs a message that
 * names the missing patch.
 */
#include <stdint.h>
#include <stddef.h>

#include "srec.h"
#include "extthunk.h"

extern void *__stdcall HeapAlloc(void *heap, unsigned flags, size_t bytes);
extern void *__stdcall GetProcessHeap(void);
extern int __stdcall WriteFile(void *h, const void *buf, unsigned n,
                               unsigned *written, void *ov);
extern void __stdcall ExitProcess(unsigned code);

int _fltused = 1;
#define STD_OUTPUT_HANDLE ((unsigned)-11)

void *memcpy(void *dst, const void *src, size_t n) {
  unsigned char *d = (unsigned char *)dst;
  const unsigned char *s = (const unsigned char *)src;
  size_t i;
  for (i = 0; i < n; i++) d[i] = s[i];
  return dst;
}
void *memset(void *dst, int c, size_t n) {
  unsigned char *d = (unsigned char *)dst;
  size_t i;
  for (i = 0; i < n; i++) d[i] = (unsigned char)c;
  return dst;
}
size_t strlen(const char *s) {
  size_t n = 0;
  while (s[n]) n++;
  return n;
}

static int g_checks, g_failures;

static void con_write(const char *s, unsigned n) {
  unsigned written = 0;
  WriteFile((void *)(long long)STD_OUTPUT_HANDLE, s, n, &written, 0);
}
static void con_puts(const char *s) { con_write(s, (unsigned)strlen(s)); }

static void check(int ok, const char *what) {
  g_checks++;
  if (ok) {
    con_puts("PASS ");
  } else {
    g_failures++;
    con_puts("FAIL ");
  }
  con_puts(what);
  con_puts("\n");
}

/* log sink: remembers what the allocator said */
static char g_log[512];
static void log_sink(const char *msg, void *user) {
  (void)user;
  if (g_log[0]) return;
  {
    unsigned i = 0;
    for (; msg[i] && i + 1 < sizeof g_log; i++) g_log[i] = msg[i];
    g_log[i] = 0;
  }
}
static const char *find_substr(const char *hay, const char *needle) {
  size_t n = strlen(needle);
  if (n == 0) return hay;
  for (; *hay; hay++) {
    size_t i = 0;
    while (i < n && hay[i] == needle[i]) i++;
    if (i == n) return hay;
  }
  return 0;
}

static uint8_t g_mem[0x00100000];
static cpu_t g_test_cpu;

static void handler(cpu_t *c) { extthunk_stdcall_ret(c, 0); }

void mainCRTStartup(void) {
  uint32_t addr;

  con_puts("== enclave guest thunk allocator, unpatched-srec build ==\n");
  memset(&g_test_cpu, 0, sizeof g_test_cpu);
  g_test_cpu.mem = g_mem;
  g_test_cpu.mem_size = sizeof g_mem;

  extthunk_set_log(log_sink, 0);

  check(extthunk_hooks_installed() == 0,
        "without the srec.h patch the dispatcher hooks are NOT installed");
  addr = extthunk_register("thunk_x", handler);
  check(addr == 0, "registration returns 0 instead of a dead guest address");
  check(extthunk_lookup("thunk_x") == 0, "nothing is registered");
  check(extthunk_is_thunk(EXTTHUNK_DEFAULT_BASE) == 0,
        "the arena runs nothing");
  check(find_substr(g_log, "srec.h is not patched") != 0,
        "the reason is logged once (SREC_EXT_THUNK_HOOKS missing)");

  con_puts("== ");
  con_puts(g_failures ? "RESULT: FAIL\n" : "RESULT: PASS\n");
  if (g_failures) ExitProcess(1);
  ExitProcess(0);
}