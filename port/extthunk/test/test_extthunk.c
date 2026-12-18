/* test_extthunk.c -- host test for the run-time guest thunk allocator.
 *
 * Built for x86_64-pc-windows-msvc, freestanding (no CRT: entry point is
 * mainCRTStartup, linked with ld.lld against kernel32.Lib) exactly like
 * port/gles/test/build_test.py and port/win32/src/test_win32.c.  The test
 * supplies the libc subset it needs, so the binary requires nothing but
 * kernel32.
 *
 * It links the REAL src/srec/runtime/srec_core.c (patched by build_test.py with
 * the exact hunks from README.md), the real port/gles compatibility layer and
 * the real extthunk/win_gl_ext sources.  Nothing is faked except the generated
 * tables (g_funcs/g_thunks) and the two platform hooks the runtime expects, so
 * what is verified here is the code the game will run:
 *
 *   - three different handlers with three different stdcall arities, driven
 *     through srec_dispatch() exactly as `call [eax]` drives them: the right C
 *     function runs, it sees the right arguments, cpu->esp is restored exactly
 *     and cpu->pc is the guest return address;
 *   - extthunk_lookup() is stable for a known name and 0 for an unknown one;
 *   - arena exhaustion returns 0 without consuming capacity or touching guest
 *     memory;
 *   - import thunks and runtime thunks coexist (both dispatch);
 *   - the extension string lists exactly the families whose entry points all
 *     resolve, and the guest-visible copy matches the host copy;
 *   - wglGetProcAddress / glLockArraysEXT / glActiveTextureARB work through
 *     their stdcall frames, including the zero-argument
 *     wglGetExtensionsStringEXT ABI that RndrGL.dll actually uses.
 */
#include <stdint.h>
#include <stddef.h>

#include "win32_internal.h"  /* the shim's stdcall plumbing and libc subset     */
#include "srec.h"
#include "imports_gen.h"     /* srec_import_table, for the dummy import table  */
#include "extthunk.h"
#include "win_gl_ext.h"
#include "gl_compat.h"

/* ---------------------------------------------------------------------- */
/* Freestanding host support                                              */
/* ---------------------------------------------------------------------- */
extern void *__stdcall HeapAlloc(void *heap, unsigned flags, size_t bytes);
extern int __stdcall HeapFree(void *heap, unsigned flags, void *p);
extern void *__stdcall GetProcessHeap(void);
extern int __stdcall WriteFile(void *h, const void *buf, unsigned n,
                               unsigned *written, void *ov);
extern void __stdcall ExitProcess(unsigned code);

/* clang emits a reference to this for any floating-point code in a
 * freestanding MSVC-target build. */
int _fltused = 1;


void *memcpy(void *dst, const void *src, size_t n) {
  unsigned char *d = (unsigned char *)dst;
  const unsigned char *s = (const unsigned char *)src;
  size_t i;
  for (i = 0; i < n; i++) d[i] = s[i];
  return dst;
}
void *memmove(void *dst, const void *src, size_t n) {
  unsigned char *d = (unsigned char *)dst;
  const unsigned char *s = (const unsigned char *)src;
  if (d == s || n == 0) return dst;
  if (d < s) {
    size_t i;
    for (i = 0; i < n; i++) d[i] = s[i];
  } else {
    size_t i = n;
    while (i--) d[i] = s[i];
  }
  return dst;
}
void *memset(void *dst, int c, size_t n) {
  unsigned char *d = (unsigned char *)dst;
  size_t i;
  for (i = 0; i < n; i++) d[i] = (unsigned char)c;
  return dst;
}
int memcmp(const void *a, const void *b, size_t n) {
  const unsigned char *x = (const unsigned char *)a;
  const unsigned char *y = (const unsigned char *)b;
  size_t i;
  for (i = 0; i < n; i++) if (x[i] != y[i]) return (int)x[i] - (int)y[i];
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
  return n ? (int)(unsigned char)*a - (int)(unsigned char)*b : 0;
}
char *strcpy(char *d, const char *s) {
  char *r = d;
  while ((*d++ = *s++) != 0) {}
  return r;
}
char *strncpy(char *d, const char *s, size_t n) {
  size_t i = 0;
  for (; i < n && s[i]; i++) d[i] = s[i];
  for (; i < n; i++) d[i] = 0;
  return d;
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

void *malloc(size_t n) { return HeapAlloc(GetProcessHeap(), 0, n); }
void free(void *p) {
  if (p) HeapFree(GetProcessHeap(), 0, p);
}
void *realloc(void *p, size_t n) {
  void *q = malloc(n);
  if (q && p) {
    /* the layer only reallocs small bookkeeping blocks in this test path */
    memcpy(q, p, n < 16 ? n : 16);
    free(p);
  }
  return q;
}

/* ---------------------------------------------------------------------- */
/* Console                                                                */
/* ---------------------------------------------------------------------- */
static int g_checks, g_failures;

static void con_write(const char *s, unsigned n) {
  unsigned written = 0;
  WriteFile((void *)(long long)(unsigned)-11, s, n, &written, 0);
}
static void con_puts(const char *s) { con_write(s, (unsigned)strlen(s)); }

static void print_int(long v) {
  char buf[24];
  int n = 0;
  unsigned long u;
  if (v < 0) { con_puts("-"); u = (unsigned long)(-v); } else u = (unsigned long)v;
  if (u == 0) buf[n++] = '0';
  while (u) { buf[n++] = (char)('0' + (u % 10)); u /= 10; }
  while (n) con_write(&buf[--n], 1);
}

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

/* ---------------------------------------------------------------------- */
/* Symbols the recompilation runtime expects to find                       */
/* ---------------------------------------------------------------------- */
#define GUEST_MEM_SIZE 0x02000000u          /* 32 MiB flat guest memory      */
#define GUEST_STACK    0x00100000u          /* guest stack area              */

static uint8_t g_mem[GUEST_MEM_SIZE];
static cpu_t g_test_cpu;

/* A recompiled guest function; never entered by this test (every dispatch here
 * lands on an import thunk, a runtime thunk or the host sentinel). */
static int g_guest_fn_hits;
static void guest_fn_never_called(cpu_t *c) {
  (void)c;
  g_guest_fn_hits++;
}

const srec_fn_entry g_funcs[] = {
  { 0x00401000u, guest_fn_never_called }
};
const unsigned g_func_count = 1;

/* A stand-in for one entry of port/srec/out_gen/imports_gen.c: an import thunk
 * at the fixed address the loader binds, with one stdcall argument. */
static int g_import_hits;
static uint32_t g_import_arg;
static void import_thunk_0(cpu_t *c) {
  g_import_hits++;
  g_import_arg = extthunk_arg(c, 0);
  extthunk_stdcall_ret(c, 1);
}
const srec_thunk_entry g_thunks[] = {
  { 0x00E00000u, import_thunk_0 }
};
const unsigned g_thunk_count = 1;

const srec_import_table g_import_tables[] = { { 0, 0, 0 } };
const unsigned g_import_table_count = 0;

/* The audio layer's COM trampoline hook (weak fallbacks in the real build). */
int win_audio_com_dispatch_probe(uint32_t pc) { (void)pc; return 0; }
int win_audio_com_dispatch(cpu_t *cpu, uint32_t pc) {
  (void)cpu; (void)pc; return 0;
}

/* The handful of Win32-shim helpers that port/gles/src/win_opengl32.c links
 * against (test_shim.c in that layer provides the same ones). */
#define SHIM_SCRATCH 0x000C0000u
uint32_t win32_va_alloc(cpu_t *cpu, uint32_t addr, uint32_t size,
                        uint32_t type, uint32_t protect) {
  (void)cpu; (void)addr; (void)size; (void)type; (void)protect;
  return SHIM_SCRATCH;
}
unsigned g_strcpy_out(cpu_t *cpu, uint32_t addr, char *dst, unsigned cap) {
  unsigned i = 0;
  if (cap == 0) return 0;
  while (i + 1 < cap) {
    char c = (char)extthunk_guest_load8(cpu, addr + i);
    dst[i] = c;
    if (!c) return i;
    i++;
  }
  dst[i] = 0;
  return i;
}
void g_strcpy_in(cpu_t *cpu, char *dst, unsigned cap, const char *src) {
  uint32_t a = (uint32_t)(uintptr_t)dst;
  uint32_t i = 0;
  if (!cap) return;
  while (src[i] && i + 1 < cap) {
    extthunk_guest_store32(cpu, a + i, (uint32_t)(uint8_t)src[i]);
    i++;
  }
  extthunk_guest_store32(cpu, a + i, 0);
}
unsigned g_wstrcpy_out(cpu_t *cpu, uint32_t addr, WCHAR *dst, unsigned cap) {
  (void)cpu; (void)addr;
  if (cap) dst[0] = 0;
  return 0;
}

int win32_trace_level;
static int g_shim_logs;
void win32_logf(const char *fmt, ...) {
  (void)fmt;
  g_shim_logs++;
}
void win32_trace(const char *dll, const char *fn, const char *fmt, ...) {
  (void)dll; (void)fn; (void)fmt;
}

/* Runtime logging: the test asserts state, and one halt is expected. */
void srec_logf(const char *fmt, ...) { (void)fmt; }

void *srec_alloc(size_t n) { return malloc(n); }
uint64_t srec_os_ticks(void) { return 0; }

/* ---------------------------------------------------------------------- */
/* Frame helpers                                                          */
/* ---------------------------------------------------------------------- */
/* Build a stdcall frame the way the guest does -- arguments pushed right to
 * left, then the return address -- aim cpu->pc at `thunk` and let the real
 * dispatcher run it.  Returns the value the shim left in eax, or 0xDEADBEEF
 * when esp/pc did not end up where the stdcall contract requires. */
#define FRAME_BAD 0xDEADBEEFu

static uint32_t run_thunk(uint32_t thunk, const uint32_t *args,
                          unsigned nargs) {
  uint32_t sp = GUEST_STACK;
  uint32_t caller_sp = sp + 4u + 4u * nargs;
  unsigned i;
  for (i = 0; i < nargs; i++)
    extthunk_guest_store32(&g_test_cpu, sp + 4u + 4u * i, args[i]);
  extthunk_guest_store32(&g_test_cpu, sp, SREC_HOST_SENTINEL);
  g_test_cpu.esp = sp;
  g_test_cpu.eax = 0;
  g_test_cpu.pc = thunk;
  g_test_cpu.halt = 0;
  srec_dispatch(&g_test_cpu);
  if (g_test_cpu.pc != SREC_HOST_SENTINEL || g_test_cpu.esp != caller_sp) return FRAME_BAD;
  return g_test_cpu.eax;
}

static int frame_ok(uint32_t result) { return result != FRAME_BAD; }

static void reset_cpu(void) {
  memset(&g_test_cpu, 0, sizeof g_test_cpu);
  g_test_cpu.mem = g_mem;
  g_test_cpu.mem_size = GUEST_MEM_SIZE;
  g_test_cpu.esp = GUEST_STACK + 0x1000;
  g_test_cpu.pc = 0;
  g_test_cpu.halt = 0;
}

/* ---------------------------------------------------------------------- */
/* Handlers registered in the arena                                       */
/* ---------------------------------------------------------------------- */
static int g_h0_calls;
static uint32_t g_h0_esp;
static int g_h2_calls;
static uint32_t g_h2_a, g_h2_b;
static int g_h3_calls;
static uint32_t g_h3_a, g_h3_b, g_h3_c;

static void handler_noargs(cpu_t *c) {
  g_h0_calls++;
  g_h0_esp = c->esp;                 /* the frame still holds the return addr */
  extthunk_stdcall_ret(c, 0);
}

static void handler_two(cpu_t *c) {
  g_h2_calls++;
  g_h2_a = extthunk_arg(c, 0);
  g_h2_b = extthunk_arg(c, 1);
  extthunk_stdcall_ret(c, 2);
}

static void handler_three(cpu_t *c) {
  g_h3_calls++;
  g_h3_a = extthunk_arg(c, 0);
  g_h3_b = extthunk_arg(c, 1);
  g_h3_c = extthunk_arg(c, 2);
  extthunk_stdcall_ret_val(c, 3, 0x5A5A5A5Au);
}

/* ---------------------------------------------------------------------- */
/* Guest helpers                                                          */
/* ---------------------------------------------------------------------- */
static void put_guest_string(uint32_t addr, const char *s) {
  uint32_t i = 0;
  for (; s[i]; i++) g_mem[addr + i] = (uint8_t)s[i];
  g_mem[addr + i] = 0;
}

static uint32_t get_guest_u32(uint32_t addr) {
  uint32_t v = 0;
  memcpy(&v, g_mem + addr, 4);
  return v;
}

static uint32_t f2u(float f) {
  uint32_t u;
  memcpy(&u, &f, 4);
  return u;
}

/* ====================================================================== */
/* 1. arena and registration                                              */
/* ====================================================================== */
static void test_registration(void) {
  uint32_t a1, a2, a3, base, cap;

  con_puts("-- arena and registration --\n");
  extthunk_set_arena(EXTTHUNK_DEFAULT_BASE, EXTTHUNK_DEFAULT_BYTES);
  base = extthunk_base();
  cap = extthunk_capacity();
  check(base == 0x00F00000u, "the default arena sits at 0x00F00000");
  check(cap == 4096, "a 1 MiB arena with 16-byte slots caps at 4096 thunks");
  check(extthunk_end() == base + cap * 16u, "arena end is consistent");
  check(!extthunk_arena_overlaps(0x00E00000u, 0x00E00000u + 338u * 16u),
        "the arena does not overlap the import thunk range");
  check(!extthunk_arena_overlaps(0x00400000u, 0x00A00000u),
        "the arena does not overlap Enclave.exe's image range");

  a1 = extthunk_register("thunk_noargs", handler_noargs);
  a2 = extthunk_register("thunk_two", handler_two);
  a3 = extthunk_register("thunk_three", handler_three);
  check(a1 != 0 && a2 != 0 && a3 != 0, "three handlers registered");
  check(a1 == base && a2 == base + 16u && a3 == base + 32u,
        "thunks are handed out in order, 16 bytes apart");
  check(extthunk_count() == 3, "the allocator accounts for three thunks");

  check(extthunk_lookup("thunk_two") == a2,
        "extthunk_lookup returns the same address for the same name");
  check(extthunk_lookup("thunk_two") == a2, "lookup is stable across calls");
  check(extthunk_lookup("glNotAnEntryPoint") == 0,
        "extthunk_lookup returns 0 for an unknown name");
  check(extthunk_lookup("") == 0, "extthunk_lookup returns 0 for an empty name");

  check(extthunk_fn(a2) == handler_two, "extthunk_fn resolves the handler");
  check(extthunk_name(a2) != 0 && strcmp(extthunk_name(a2), "thunk_two") == 0,
        "extthunk_name resolves the registered name");
  check(extthunk_fn(a1 + 1u) == 0, "an address between thunks is not a thunk");

  check(extthunk_is_thunk(a1) && extthunk_is_thunk(a3),
        "extthunk_is_thunk accepts registered addresses");
  check(!extthunk_is_thunk(base + 48u), "an unregistered arena slot is not a thunk");
  check(!extthunk_is_thunk(base - 16u), "an address below the arena is not a thunk");
  check(!extthunk_is_thunk(0x00E00000u), "an import thunk address is not ours");

  check(extthunk_register("thunk_two", handler_two) == a2,
        "re-registering a name returns the same address");
  check(extthunk_count() == 3, "re-registering a name does not consume a slot");

  {
    char longname[EXTTHUNK_NAME_MAX + 8];
    unsigned i;
    for (i = 0; i < sizeof longname - 1; i++) longname[i] = 'x';
    longname[sizeof longname - 1] = 0;
    check(extthunk_register(longname, handler_two) == 0,
          "a name longer than 47 characters is refused");
    check(extthunk_register("", handler_two) == 0, "an empty name is refused");
    check(extthunk_register("thunk_nullfn", 0) == 0, "a NULL handler is refused");
    check(extthunk_count() == 3, "refused registrations do not consume slots");
  }
}

/* ====================================================================== */
/* 2. stdcall dispatch through the real srec_dispatch()                   */
/* ====================================================================== */
static void test_dispatch(void) {
  uint32_t a1, a2, a3, args[3], result;

  con_puts("-- stdcall dispatch through srec_dispatch --\n");
  a1 = extthunk_lookup("thunk_noargs");
  a2 = extthunk_lookup("thunk_two");
  a3 = extthunk_lookup("thunk_three");

  result = run_thunk(a1, args, 0);
  check(frame_ok(result), "0-arg thunk: esp restored, pc == return address");
  check(g_h0_calls == 1, "0-arg thunk: the registered C function ran");
  check(g_h0_esp == GUEST_STACK, "0-arg thunk: saw the frame at the caller's esp");

  args[0] = 0xC0FFEE01u;
  args[1] = 0xC0FFEE02u;
  result = run_thunk(a2, args, 2);
  check(frame_ok(result), "2-arg thunk: esp restored, pc == return address");
  check(g_h2_calls == 1, "2-arg thunk: the registered C function ran");
  check(g_h2_a == 0xC0FFEE01u && g_h2_b == 0xC0FFEE02u,
        "2-arg thunk: the shim read both arguments at [esp+4+4n]");

  args[0] = 0x11111111u;
  args[1] = 0x22222222u;
  args[2] = 0x33333333u;
  result = run_thunk(a3, args, 3);
  check(frame_ok(result), "3-arg thunk: esp restored, pc == return address");
  check(g_h3_calls == 1, "3-arg thunk: the registered C function ran");
  check(g_h3_a == 0x11111111u && g_h3_b == 0x22222222u && g_h3_c == 0x33333333u,
        "3-arg thunk: all three arguments arrived");
  check(result == 0x5A5A5A5Au, "3-arg thunk: the return value reached eax");

  result = run_thunk(a2, args, 2);
  check(frame_ok(result) && g_h2_calls == 2,
        "a thunk can be called repeatedly (no leftover frame state)");

  /* import thunks still work: the patched srec_is_thunk must not shadow them */
  args[0] = 0xABCDEF01u;
  result = run_thunk(0x00E00000u, args, 1);
  check(frame_ok(result), "import thunk: esp restored, pc == return address");
  check(g_import_hits == 1 && g_import_arg == 0xABCDEF01u,
        "import thunk: still dispatched to its shim after the patch");
  check(g_guest_fn_hits == 0, "no recompiled guest function was entered");
}

/* ====================================================================== */
/* 3. arena exhaustion                                                    */
/* ====================================================================== */
static void test_overflow(void) {
  uint32_t small_base = 0x00F80000u;
  uint32_t before[8], after[8], cargs[2];
  uint32_t a, b, c, r;
  int i, untouched = 1;

  con_puts("-- arena exhaustion --\n");
  extthunk_reset();
  extthunk_set_arena(small_base, 32);        /* exactly two 16-byte slots */
  check(extthunk_capacity() == 2, "a 32-byte arena provides two slots");

  for (i = 0; i < 8; i++) before[i] = get_guest_u32(small_base + 4u * (uint32_t)i);
  a = extthunk_register("small_a", handler_two);
  b = extthunk_register("small_b", handler_three);
  c = extthunk_register("small_c", handler_noargs);
  for (i = 0; i < 8; i++) after[i] = get_guest_u32(small_base + 4u * (uint32_t)i);
  for (i = 0; i < 8; i++) if (before[i] != after[i]) untouched = 0;

  check(a == small_base && b == small_base + 16u,
        "the two available slots were handed out");
  check(c == 0, "the third registration returns 0 (arena exhausted)");
  check(extthunk_count() == 2, "a refused registration does not consume a slot");
  check(untouched, "the arena bytes in guest memory were not corrupted");
  check(extthunk_lookup("small_a") == a && extthunk_lookup("small_b") == b,
        "the two registered thunks still resolve after the refusal");
  check(extthunk_lookup("small_c") == 0, "the refused name does not resolve");
  check(!extthunk_is_thunk(small_base + 32u),
        "the address past the arena is not a thunk");

  cargs[0] = 0x0000FFFFu;
  cargs[1] = 1000u;
  r = run_thunk(a, cargs, 2);
  check(frame_ok(r), "a thunk from a nearly full arena still dispatches");
  check(g_h2_a == 0x0000FFFFu && g_h2_b == 1000u,
        "that thunk still saw its arguments");
  check(extthunk_register("small_a", handler_two) == a,
        "a known name still resolves when the arena is full");

  extthunk_reset();
  extthunk_set_arena(EXTTHUNK_DEFAULT_BASE, EXTTHUNK_DEFAULT_BYTES);
  check(extthunk_capacity() == 4096, "the default arena can be restored");
  check(extthunk_count() == 0, "a reset drops every registration");
}

/* ====================================================================== */
/* 4. guest memory helpers                                                */
/* ====================================================================== */
static void test_guest_helpers(void) {
  char buf[32];
  uint32_t n;

  con_puts("-- guest memory helpers --\n");
  put_guest_string(0x00080000u, "glSomethingARB");
  n = extthunk_guest_string(&g_test_cpu, 0x00080000u, buf, sizeof buf);
  check(n == 14 && strcmp(buf, "glSomethingARB") == 0,
        "extthunk_guest_string copies a guest string");
  memset(g_mem + GUEST_MEM_SIZE - 4u, 'x', 4);   /* no terminator available */
  n = extthunk_guest_string(&g_test_cpu, GUEST_MEM_SIZE - 4u, buf, sizeof buf);
  check(n == 0 && buf[0] == 0,
        "an unterminated string at the end of memory is refused");
  check(!extthunk_guest_range(&g_test_cpu, GUEST_MEM_SIZE, 4),
        "extthunk_guest_range rejects an out-of-bounds address");
  check(extthunk_guest_load32(&g_test_cpu, GUEST_MEM_SIZE + 16u) == 0,
        "an out-of-bounds load returns 0 instead of faulting the host");
  check(extthunk_arg(&g_test_cpu, 1000000u) == 0,
        "an out-of-range argument index reads 0 instead of faulting");
}

/* ====================================================================== */
/* 5. the GL extension bridge, safe profile                               */
/* ====================================================================== */
static const char *const k_multitex_procs[] = {
  "glActiveTextureARB", "glClientActiveTextureARB",
  "glMultiTexCoord2fARB", "glMultiTexCoord2fvARB",
  "glMultiTexCoord3fARB", "glMultiTexCoord3fvARB",
  "glMultiTexCoord4fARB", "glMultiTexCoord4fvARB"
};

static void test_ext_bridge_safe(void) {
  const char *gl, *wgl;
  uint32_t gstr, len, i, addr, args[2], r;
  char guest_copy[512];
  unsigned k;

  con_puts("-- GL extension bridge (safe profile) --\n");
  glc_init();
  reset_cpu();
  winext_gl_set_profile(WINEXT_PROFILE_SAFE);
  extthunk_reset();
  winext_gl_set_profile(WINEXT_PROFILE_SAFE);   /* force a fresh registration */

  gl = winext_gl_extension_string_native();
  wgl = winext_wgl_extension_string_native();
  check(strcmp(gl, "GL_EXT_texture_compression_s3tc GL_EXT_bgra "
                   "GL_EXT_compiled_vertex_array") == 0,
        "safe profile advertises exactly the served GL families");
  check(find_substr(gl, "GL_ARB_multitexture") == 0,
        "safe profile does not advertise GL_ARB_multitexture");
  check(find_substr(gl, "GL_ARB_vertex_program") == 0,
        "safe profile does not advertise GL_ARB_vertex_program");
  check(find_substr(gl, "GL_EXT_secondary_color") == 0,
        "safe profile does not advertise GL_EXT_secondary_color");
  check(wgl[0] == 0, "safe profile advertises no WGL extensions");

  gstr = winext_gl_extension_string(&g_test_cpu);
  len = (uint32_t)strlen(gl);
  check(gstr != 0 && extthunk_guest_range(&g_test_cpu, gstr, len + 1),
        "the extension string has a permanent guest home");
  for (i = 0; i <= len; i++) guest_copy[i] = (char)g_mem[gstr + i];
  guest_copy[len] = 0;
  check(strcmp(guest_copy, gl) == 0, "the guest copy matches the host string");

  addr = winext_gl_proc_address(&g_test_cpu, "glLockArraysEXT");
  check(addr != 0 && addr == extthunk_lookup("glLockArraysEXT"),
        "glLockArraysEXT resolves to an arena thunk");
  check(winext_gl_proc_address(&g_test_cpu, "glUnlockArraysEXT") != 0,
        "glUnlockArraysEXT resolves (its family is advertised)");
  check(winext_gl_proc_address(&g_test_cpu, "glActiveTextureARB") == 0,
        "glActiveTextureARB is refused in the safe profile");
  check(winext_gl_proc_address(&g_test_cpu, "glColorTableEXT") == 0,
        "glColorTableEXT (paletted textures) is refused");
  check(winext_gl_proc_address(&g_test_cpu, "glProgramStringARB") == 0,
        "glProgramStringARB is refused (no GLSL vertex-program path)");
  check(winext_lookup_misses() >= 3, "refused lookups are counted");

  /* the plug-in gates a family on the string: an unadvertised family must not
   * be served either, or the two halves would disagree */
  {
    int served = 0;
    for (k = 0; k < sizeof k_multitex_procs / sizeof k_multitex_procs[0]; k++)
      if (winext_gl_proc_address(&g_test_cpu, k_multitex_procs[k])) served = 1;
    check(find_substr(gl, "GL_ARB_multitexture") == 0 && !served,
          "an unadvertised family is not served either (string and procs agree)");
  }

  /* glLockArraysEXT through its stdcall frame: 2 arguments, no return value */
  args[0] = 0;
  args[1] = 1000;
  r = run_thunk(addr, args, 2);
  check(frame_ok(r), "glLockArraysEXT pops its two arguments and returns");
}

/* ====================================================================== */
/* 6. wglGetProcAddress / wglGetExtensionsString* stdcall frames           */
/* ====================================================================== */
static void test_wgl_shims(void) {
  uint32_t shim, ext_str, args[1], r;

  con_puts("-- wglGetProcAddress and the WGL extension strings --\n");
  shim = extthunk_register("__test_wglGetProcAddress",
                           winext_win_wglGetProcAddress);
  ext_str = extthunk_register("__test_wglGetExtensionsStringEXT",
                              winext_win_wglGetExtensionsStringEXT);
  check(shim != 0 && ext_str != 0, "the WGL shims registered");

  put_guest_string(0x00090200u, "glLockArraysEXT");
  args[0] = 0x00090200u;
  r = run_thunk(shim, args, 1);
  check(frame_ok(r) && r == extthunk_lookup("glLockArraysEXT"),
        "wglGetProcAddress(\"glLockArraysEXT\") returns its guest thunk");

  put_guest_string(0x00090200u, "glCombinerInputNV");
  args[0] = 0x00090200u;
  r = run_thunk(shim, args, 1);
  check(frame_ok(r) && r == 0,
        "wglGetProcAddress(\"glCombinerInputNV\") returns NULL");

  /* RndrGL.dll calls the wglGetExtensionsStringEXT pointer with ZERO arguments
   * (disassembly at 0x1003A6C0): the shim must pop zero, which run_thunk()
   * verifies through the exact esp check. */
  r = run_thunk(ext_str, 0, 0);
  check(frame_ok(r), "wglGetExtensionsStringEXT pops ZERO arguments (plug-in ABI)");
  check(r == winext_wgl_extensions_string(&g_test_cpu),
        "it returns the guest WGL extension string");
}

/* ====================================================================== */
/* 7. the GL extension bridge, experimental profile                       */
/* ====================================================================== */
static void test_ext_bridge_experimental(void) {
  const char *gl, *wgl;
  unsigned k;
  int all = 1, iv[2], n;
  uint32_t args[4], r, unit1 = 0x84C1u;      /* GL_TEXTURE1_ARB */
  float f;

  con_puts("-- GL extension bridge (experimental profile) --\n");
  winext_gl_set_profile(WINEXT_PROFILE_EXPERIMENTAL);
  gl = winext_gl_extension_string_native();
  wgl = winext_wgl_extension_string_native();
  check(find_substr(gl, "GL_ARB_multitexture") != 0,
        "experimental profile advertises GL_ARB_multitexture");
  check(find_substr(gl, "GL_EXT_secondary_color") != 0,
        "experimental profile advertises GL_EXT_secondary_color");
  check(find_substr(gl, "GL_EXT_fog_coord") != 0,
        "experimental profile advertises GL_EXT_fog_coord");
  check(find_substr(wgl, "WGL_EXT_extensions_string") != 0,
        "experimental profile advertises WGL_EXT_extensions_string");

  for (k = 0; k < sizeof k_multitex_procs / sizeof k_multitex_procs[0]; k++)
    if (!winext_gl_proc_address(&g_test_cpu, k_multitex_procs[k])) all = 0;
  check(all, "all eight GL_ARB_multitexture entry points are served");
  check(winext_gl_proc_address(&g_test_cpu, "glSecondaryColor3fEXT") != 0 &&
            winext_gl_proc_address(&g_test_cpu, "glFogCoordfEXT") != 0,
        "the secondary-colour and fog-coord entry points are served");

  /* the guest copy was rebuilt for the new profile */
  {
    uint32_t gstr = winext_gl_extension_string(&g_test_cpu);
    uint32_t len = (uint32_t)strlen(gl), i;
    char copy[512];
    check(gstr != 0 && extthunk_guest_range(&g_test_cpu, gstr, len + 1),
          "the experimental string has a guest home");
    for (i = 0; i <= len && i < sizeof copy - 1; i++) copy[i] = (char)g_mem[gstr + i];
    copy[len < sizeof copy ? len : sizeof copy - 1] = 0;
    check(strcmp(copy, gl) == 0, "the guest copy matches the new host string");
  }

  /* glActiveTextureARB really reaches the layer's per-unit state */
  glc_st.active_unit = 0;
  args[0] = unit1;
  r = run_thunk(extthunk_lookup("glActiveTextureARB"), args, 1);
  check(frame_ok(r) && glc_st.active_unit == 1,
        "glActiveTextureARB(GL_TEXTURE1_ARB) set the layer's active unit");

  /* glMultiTexCoord2fARB feeds unit 1's immediate texture coordinate */
  args[0] = unit1;
  args[1] = f2u(0.25f);
  args[2] = f2u(0.75f);
  r = run_thunk(extthunk_lookup("glMultiTexCoord2fARB"), args, 3);
  f = 0.0f;
  memcpy(&f, &glc_st.cur_tex[1][0], 4);
  check(frame_ok(r) && f > 0.2499f && f < 0.2501f,
        "glMultiTexCoord2fARB stored unit 1's s coordinate in the layer");
  memcpy(&f, &glc_st.cur_tex[1][1], 4);
  check(f > 0.7499f && f < 0.7501f,
        "glMultiTexCoord2fARB stored unit 1's t coordinate in the layer");
  check(glc_st.active_unit == 1, "the active unit was restored after the call");

  /* ... and why the family still cannot be enabled for the real game: the
   * plug-in requires GL_MAX_TEXTURE_UNITS >= 2 (RndrGL.dll 0x1003A7EE). */
  n = glc_get_integerv(GL_MAX_TEXTURE_UNITS, iv, 2);
  check(n == 1 && iv[0] == 1,
        "GL_MAX_TEXTURE_UNITS is still 1, so the plug-in would refuse the family");

  /* back to the default profile */
  winext_gl_set_profile(WINEXT_PROFILE_SAFE);
  check(strcmp(winext_gl_extension_string_native(),
               "GL_EXT_texture_compression_s3tc GL_EXT_bgra "
               "GL_EXT_compiled_vertex_array") == 0,
        "switching back to the safe profile restores the honest string");
}

/* ====================================================================== */
/* 8. the real, patched port/gles entry points                            */
/* ====================================================================== */
/* win_opengl32.c is compiled from the *wiring-patched* copy, so these are the
 * functions the game will actually run -- not stand-ins. */
extern void win_opengl32_wglGetProcAddress(cpu_t *cpu);
extern void win_opengl32_glGetString(cpu_t *cpu);

/* Call a Win32-shim style entry point directly with a guest stdcall frame (the
 * dispatcher is not involved: the import thunk in imports_gen.c would do
 * exactly this).  Returns eax, or FRAME_BAD when the shim did not pop exactly
 * its arguments and set pc to the return address. */
static uint32_t call_stub(void (*fn)(cpu_t *), const uint32_t *args,
                          unsigned nargs) {
  uint32_t sp = GUEST_STACK;
  uint32_t caller_sp = sp + 4u + 4u * nargs;
  unsigned i;
  for (i = 0; i < nargs; i++)
    extthunk_guest_store32(&g_test_cpu, sp + 4u + 4u * i, args[i]);
  extthunk_guest_store32(&g_test_cpu, sp, SREC_HOST_SENTINEL);
  g_test_cpu.esp = sp;
  g_test_cpu.pc = 0;
  g_test_cpu.eax = 0;
  g_test_cpu.halt = 0;
  fn(&g_test_cpu);
  if (g_test_cpu.esp != caller_sp || g_test_cpu.pc != SREC_HOST_SENTINEL)
    return FRAME_BAD;
  return g_test_cpu.eax;
}

static void test_real_entry_points(void) {
  uint32_t args[2], r, len, i;
  char guest_copy[512];
  const char *gl;

  con_puts("-- the real patched win_opengl32 entry points --\n");
  winext_gl_set_profile(WINEXT_PROFILE_SAFE);
  glc_init();
  reset_cpu();

  /* wglGetProcAddress is the entry point the renderer calls four times */
  put_guest_string(0x00090400u, "glLockArraysEXT");
  args[0] = 0x00090400u;
  r = call_stub(win_opengl32_wglGetProcAddress, args, 1);
  check(frame_ok(r), "wglGetProcAddress: esp restored, pc == return address");
  check(r != 0 && r == extthunk_lookup("glLockArraysEXT"),
        "the real wglGetProcAddress returns the extension's guest thunk");
  check(extthunk_is_thunk(r),
        "the returned address is a live run-time thunk");

  put_guest_string(0x00090400u, "glVertexArrayRangeNV");
  args[0] = 0x00090400u;
  r = call_stub(win_opengl32_wglGetProcAddress, args, 1);
  check(frame_ok(r) && r == 0,
        "the real wglGetProcAddress still returns NULL for NV_vertex_array_range");

  /* glGetString(GL_EXTENSIONS) must serve the bridge's honest list */
  gl = winext_gl_extension_string_native();
  len = (uint32_t)strlen(gl);
  args[0] = 0x1F03u;                       /* GL_EXTENSIONS */
  r = call_stub(win_opengl32_glGetString, args, 1);
  check(frame_ok(r), "glGetString: esp restored, pc == return address");
  check(r != 0 && extthunk_guest_range(&g_test_cpu, r, len + 1),
        "glGetString(GL_EXTENSIONS) returns a guest pointer");
  for (i = 0; i <= len && i < sizeof guest_copy - 1; i++)
    guest_copy[i] = (char)g_mem[r + i];
  guest_copy[len] = 0;
  check(strcmp(guest_copy, gl) == 0,
        "glGetString(GL_EXTENSIONS) returns the bridge's list byte for byte");
  check(find_substr(guest_copy, "GL_EXT_compiled_vertex_array") != 0,
        "the advertised list contains the family the bridge serves");

  /* and every other glGetString name still goes through the layer */
  args[0] = 0x1F00u;                       /* GL_VENDOR */
  r = call_stub(win_opengl32_glGetString, args, 1);
  check(frame_ok(r) && r == SHIM_SCRATCH,
        "glGetString(GL_VENDOR) still uses the layer's scratch buffer");
  check((char)g_mem[r] == 'E', "glGetString(GL_VENDOR) returns the layer's text");
}

/* ====================================================================== */
/* main                                                                   */
/* ====================================================================== */
void mainCRTStartup(void) {
  con_puts("== enclave run-time guest thunk allocator test ==\n");

  reset_cpu();
  test_registration();
  test_dispatch();
  test_overflow();
  test_guest_helpers();
  test_ext_bridge_safe();
  test_wgl_shims();
  test_ext_bridge_experimental();
  test_real_entry_points();

  con_puts("== ");
  print_int(g_checks);
  con_puts(" checks, ");
  print_int(g_failures);
  con_puts(" failures ==\n");
  if (g_failures) {
    con_puts("RESULT: FAIL\n");
    ExitProcess(1);
  }
  con_puts("RESULT: PASS\n");
  ExitProcess(0);
}
