/* kernel32.c -- the Win32 process/heap/file/registry surface of the port.
 *
 * Everything in this file is portable C99: no libc beyond the four functions
 * declared in win32_internal.h, no OS calls except through os_port.c.  The
 * stub entry points at the bottom of the file follow the calling convention
 * documented in include/win32.h (stdcall, callee pops arguments).
 *
 * Sections
 *   1. global state, logging and formatting
 *   2. guest string helpers
 *   3. handle table
 *   4. guest heap arena (HeapAlloc & friends)
 *   5. guest virtual memory (VirtualAlloc & friends)
 *   6. path mapping (guest "C:\\..." -> host root)
 *   7. registry hive (advapi32 entry points live at the end of the file)
 *   8. kernel32 / advapi32 stubs
 */
#include "win32_internal.h"

/* TEMPORARY: log every successful CreateFile (asset-set diff runs). */
#define WIN32_FILE_DEBUG_FORCED 1

#include "srec.h"
#include "loader.h"
#include "imports_gen.h"

/* timing-agent diagnostic globals used by win_kernel32_Sleep (SREC_SLOW_TID /
 * SREC_SLOW_SCALE, a host timing-race A/B lever).  The host harness defines
 * them in host_main.c; the Android/ARM64 build has no host harness, so give it
 * inert fallbacks here (capload-agent, task-12: link fix after ARM64 rebuild;
 * the previous ARM64 build predates the Sleep diagnostic). */
#if defined(__ANDROID__)
int srec_slow_tid = -1;
int srec_slow_scale = 0;
#endif

/* ====================================================================== */
/* 0. helper declarations for os_port / user32 that win32.h does not name */
/* ====================================================================== */
int os_thread_release(int slot);        /* frees a thread slot (CloseHandle) */
int win32_screen_metric(int index);     /* user32.c */

/* ====================================================================== */
/* 1. Global state, logging, formatting                                   */
/* ====================================================================== */
cpu_t *win32_cpu;
uint8_t *win32_mem;
uint32_t win32_mem_size;
int win32_trace_level = 1;
int win32_sleep_real = 1;   /* SREC_SLEEP_REAL, see win32_internal.h */

uint32_t win32_va_lo, win32_va_hi;

static win32_guest_call_fn g_guest_call;
static win32_thread_body_fn g_thread_body;
static os_lock g_global_lock;
static int g_initialised;

void win32_set_guest_call(win32_guest_call_fn fn) { g_guest_call = fn; }
void win32_set_thread_body(win32_thread_body_fn fn) { g_thread_body = fn; }
win32_guest_call_fn win32_get_guest_call(void) { return g_guest_call; }
win32_thread_body_fn win32_get_thread_body(void) { return g_thread_body; }

/* ---- unsigned/signed integer to string, used by the formatter ---- */
static unsigned fmt_utoa(char *tmp, unsigned long long v, unsigned base,
                         int upper) {
  static const char *lo = "0123456789abcdef";
  static const char *up = "0123456789ABCDEF";
  const char *d = upper ? up : lo;
  unsigned n = 0;
  if (!v) { tmp[n++] = '0'; return n; }
  while (v) { tmp[n++] = d[v % base]; v /= base; }
  return n;
}

int win32_vformat(char *buf, unsigned cap, const char *fmt, va_list ap) {
  unsigned out = 0;
  char tmp[32];
  if (!cap) return 0;
  for (const char *p = fmt; *p; p++) {
    if (*p != '%') {
      if (out + 1 < cap) buf[out] = *p;
      out++;
      continue;
    }
    p++;
    int left = 0, zero = 0, plus = 0, space = 0;
    for (;; p++) {
      if (*p == '-') left = 1;
      else if (*p == '0') zero = 1;
      else if (*p == '+') plus = 1;
      else if (*p == ' ') space = 1;
      else break;
    }
    int width = 0, prec = -1;
    if (*p == '*') { width = va_arg(ap, int); p++; }
    else while (*p >= '0' && *p <= '9') { width = width * 10 + (*p - '0'); p++; }
    if (*p == '.') {
      p++;
      prec = 0;
      while (*p >= '0' && *p <= '9') { prec = prec * 10 + (*p - '0'); p++; }
    }
    int lng = 0;
    if (*p == 'l') { lng = 1; p++; if (*p == 'l') { lng = 2; p++; } }
    else if (*p == 'h') { p++; if (*p == 'h') p++; }
    else if (*p == 'z' || *p == 't' || *p == 'j') { lng = 1; p++; }
    char conv = *p;
    unsigned n = 0;
    const char *str = 0;
    char sign = 0;
    int isneg = 0;
    unsigned long long uv = 0;
    switch (conv) {
      case 'd': case 'i': {
        long long sv = lng >= 2 ? va_arg(ap, long long)
                     : lng == 1 ? (long long)va_arg(ap, long)
                                : (long long)va_arg(ap, int);
        if (sv < 0) { isneg = 1; uv = (unsigned long long)(-(sv + 1)) + 1; }
        else uv = (unsigned long long)sv;
        n = fmt_utoa(tmp, uv, 10, 0);
        if (isneg) sign = '-';
        else if (plus) sign = '+';
        else if (space) sign = ' ';
        break;
      }
      case 'u': {
        uv = lng >= 2 ? va_arg(ap, unsigned long long)
           : lng == 1 ? (unsigned long long)va_arg(ap, unsigned long)
                      : (unsigned long long)va_arg(ap, unsigned);
        n = fmt_utoa(tmp, uv, 10, 0);
        break;
      }
      case 'x': case 'X': case 'o': {
        unsigned base = conv == 'o' ? 8u : 16u;
        uv = lng >= 2 ? va_arg(ap, unsigned long long)
           : lng == 1 ? (unsigned long long)va_arg(ap, unsigned long)
                      : (unsigned long long)va_arg(ap, unsigned);
        n = fmt_utoa(tmp, uv, base, conv == 'X');
        break;
      }
      case 'p': {
        uv = (unsigned long long)(uintptr_t)va_arg(ap, void *);
        n = fmt_utoa(tmp, uv, 16, 0);
        tmp[n++] = 0;   /* keep */
        tmp[n - 1] = 0;
        /* rebuild with 0x prefix handled by pad below */
        str = 0;
        zero = 1;
        width = (int)(sizeof(void *) * 2);
        break;
      }
      case 'c': {
        tmp[0] = (char)va_arg(ap, int);
        n = 1;
        break;
      }
      case 's': {
        str = va_arg(ap, const char *);
        if (!str) str = "(null)";
        n = (unsigned)strlen(str);
        if (prec >= 0 && (unsigned)prec < n) n = (unsigned)prec;
        break;
      }
      case '%': {
        tmp[0] = '%';
        n = 1;
        break;
      }
      default:
        tmp[0] = '%';
        tmp[1] = conv;
        n = conv ? 2u : 1u;
        break;
    }
    if (sign) {
      if (out < cap - 1) buf[out] = sign;
      out++;
    }
    unsigned pad = 0;
    if ((unsigned)width > n) pad = (unsigned)width - n;
    if (!left && !(zero && (conv == 'd' || conv == 'i' || conv == 'u' ||
                            conv == 'x' || conv == 'X' || conv == 'o' ||
                            conv == 'p'))) {
      for (unsigned i = 0; i < pad; i++) {
        if (out < cap - 1) buf[out] = ' ';
        out++;
      }
      pad = 0;
    }
    if (zero && !left) {
      for (unsigned i = 0; i < pad; i++) {
        if (out < cap - 1) buf[out] = '0';
        out++;
      }
      pad = 0;
    }
    if (str) {
      for (unsigned i = 0; i < n; i++) {
        if (out < cap - 1) buf[out] = str[i];
        out++;
      }
    } else {
      /* tmp holds the digits reversed */
      for (unsigned i = n; i > 0; i--) {
        if (out < cap - 1) buf[out] = tmp[i - 1];
        out++;
      }
    }
    if (left) {
      for (unsigned i = 0; i < pad; i++) {
        if (out < cap - 1) buf[out] = ' ';
        out++;
      }
    }
  }
  buf[out < cap ? out : cap - 1] = 0;
  return (int)out;
}

int win32_format(char *buf, unsigned cap, const char *fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  int r = win32_vformat(buf, cap, fmt, ap);
  va_end(ap);
  return r;
}

/* TEMPORARY load-phase measurement: SREC_QUIET_LOAD=1 (set in host_main.c)
 * silences the per-call DirectSound trace, the per-file I/O lines and the
 * Sleep trace so the log writer itself can be ruled in or out as the cost of
 * the level load.  Everything else still prints. */
extern int srec_quiet_load;

static int win32_quiet_prefix(const char *fmt) {
  static const char *const skip[] = {
    "ds:", "  ReadFile", "ReadFile \"", "CreateFile \"", "GetFileSize \"",
    "GetFileAttributesA \"", "FindFirstFile", "Sleep("
  };
  unsigned i;
  for (i = 0; i < sizeof skip / sizeof skip[0]; i++) {
    const char *a = fmt, *b = skip[i];
    while (*b && *a == *b) { a++; b++; }
    if (!*b) return 1;
  }
  return 0;
}

void win32_logf(const char *fmt, ...) {
  char buf[1024];
  va_list ap;
  if (srec_quiet_load && win32_quiet_prefix(fmt)) return;
  va_start(ap, fmt);
  int n = win32_vformat(buf, sizeof buf - 2, fmt, ap);
  va_end(ap);
  if (n < 0) return;
  if ((unsigned)n > sizeof buf - 2) n = (int)(sizeof buf - 2);
  buf[n++] = '\n';
  buf[n] = 0;
  os_write_stderr(buf, (unsigned)n);
}

void win32_trace(const char *dll, const char *fn, const char *fmt, ...) {
  char buf[512];
  int n = win32_format(buf, sizeof buf, "[win32] %s!%s", dll, fn);
  if (fmt && *fmt && n < (int)sizeof buf - 1) {
    buf[n++] = ' ';
    va_list ap;
    va_start(ap, fmt);
    n += win32_vformat(buf + n, sizeof buf - (unsigned)n, fmt, ap);
    va_end(ap);
  }
  if (n > (int)sizeof buf - 2) n = (int)(sizeof buf - 2);
  buf[n++] = '\n';
  buf[n] = 0;
  os_write_stderr(buf, (unsigned)n);
}

/* ---- small string helpers ---- */
unsigned win32_strlcpy(char *dst, const char *src, unsigned cap) {
  unsigned i = 0;
  if (!cap) return 0;
  if (!src) { dst[0] = 0; return 0; }
  for (; src[i] && i + 1 < cap; i++) dst[i] = src[i];
  dst[i] = 0;
  return i;
}
static char lower_ch(char c) { return (c >= 'A' && c <= 'Z') ? (char)(c + 32) : c; }
int win32_stricmp(const char *a, const char *b) {
  while (*a && lower_ch(*a) == lower_ch(*b)) { a++; b++; }
  return (int)(unsigned char)lower_ch(*a) - (int)(unsigned char)lower_ch(*b);
}
int win32_strnicmp(const char *a, const char *b, unsigned n) {
  for (; n; n--, a++, b++) {
    char ca = lower_ch(*a), cb = lower_ch(*b);
    if (ca != cb) return (int)(unsigned char)ca - (int)(unsigned char)cb;
    if (!ca) break;
  }
  return 0;
}
char *win32_strchr(const char *s, int ch) {
  for (; *s; s++) if (*s == (char)ch) return (char *)s;
  return ch == 0 ? (char *)s : 0;
}

/* ====================================================================== */
/* 2. guest string helpers                                                */
/* ====================================================================== */
unsigned g_strcpy_out(cpu_t *c, uint32_t addr, char *dst, unsigned cap) {
  unsigned i = 0;
  if (!cap) return 0;
  for (;;) {
    if (!g_range(c, addr + i, 1)) { dst[i < cap ? i : cap - 1] = 0; break; }
    char ch = (char)c->mem[addr + i];
    if (i + 1 < cap) dst[i] = ch;
    if (!ch) break;
    i++;
  }
  if (i >= cap) dst[cap - 1] = 0;
  return i;
}

void g_strcpy_in(cpu_t *c, char *dst, unsigned cap, const char *src) {
  if (!cap) return;
  /* dst is a guest pointer */
  unsigned i = 0;
  for (; src[i] && i + 1 < cap; i++)
    if (g_range(c, (uint32_t)(uintptr_t)dst + i, 1)) dst[i] = src[i];
  if (g_range(c, (uint32_t)(uintptr_t)dst + i, 1)) dst[i] = 0;
}

unsigned g_wstrcpy_out(cpu_t *c, uint32_t addr, WCHAR *dst, unsigned cap) {
  unsigned i = 0;
  if (!cap) return 0;
  for (;;) {
    uint16_t code = g_ld16(c, addr + i * 2);
    if (i + 1 < cap) dst[i] = code;
    if (!code) break;
    i++;
  }
  if (i >= cap) dst[cap - 1] = 0;
  return i;
}

/* ====================================================================== */
/* 3. Handle table                                                        */
/* ====================================================================== */
static win32_handle g_handles[WIN32_HANDLE_COUNT];
static os_lock g_handle_lock;

void win32_handle_init(void) {
  memset(g_handles, 0, sizeof g_handles);
  os_lock_init(&g_handle_lock);
}

uint32_t win32_handle_alloc(uint32_t type, int32_t value, uint32_t extra) {
  uint32_t h = 0;
  os_lock_enter(&g_handle_lock, INFINITE);
  for (int i = 0; i < WIN32_HANDLE_COUNT; i++) {
    if (g_handles[i].type == HT_FREE) {
      g_handles[i].type = type;
      g_handles[i].value = value;
      g_handles[i].extra = extra;
      h = ((type & 0xFFu) << 24) | ((uint32_t)i + 1u);
      break;
    }
  }
  os_lock_leave(&g_handle_lock);
  if (!h) {
    os_tlsdata()->last_error = ERROR_TOO_MANY_OPEN_FILES;
    win32_logf("win32: handle table exhausted (type %u)", (unsigned)type);
  }
  return h;
}

static win32_handle *handle_slot(uint32_t h) {
  uint32_t idx = (h & 0x00FFFFFFu);
  if (!h || idx == 0 || idx > WIN32_HANDLE_COUNT) return 0;
  return &g_handles[idx - 1];
}

win32_handle *win32_handle_get(uint32_t h, uint32_t type) {
  win32_handle *e = handle_slot(h);
  if (!e || e->type != type) return 0;
  return e;
}
const win32_handle *win32_handle_getc(uint32_t h, uint32_t type) {
  return win32_handle_get(h, type);
}
int win32_handle_free(uint32_t h) {
  win32_handle *e;
  if (!h || h == INVALID_HANDLE_VALUE) return 0;
  os_lock_enter(&g_handle_lock, INFINITE);
  e = handle_slot(h);
  if (e && e->type != HT_FREE) {
    e->type = HT_FREE;
    e->value = 0;
    e->extra = 0;
    os_lock_leave(&g_handle_lock);
    return 1;
  }
  os_lock_leave(&g_handle_lock);
  return 0;
}
uint32_t win32_handle_find(uint32_t type, int32_t value) {
  uint32_t h = 0;
  os_lock_enter(&g_handle_lock, INFINITE);
  for (int i = 0; i < WIN32_HANDLE_COUNT; i++) {
    if (g_handles[i].type == type && g_handles[i].value == value) {
      h = ((type & 0xFFu) << 24) | ((uint32_t)i + 1u);
      break;
    }
  }
  os_lock_leave(&g_handle_lock);
  return h;
}

/* ====================================================================== */
/* 4. Guest heap arena                                                    */
/* ====================================================================== */
/* The arena lives *inside guest memory* (cpu->mem), so a pointer returned by
 * HeapAlloc is directly usable by the guest.  Classic first-fit free list
 * with a bump pointer for fresh space and neighbour coalescing on free.
 *
 *   block header (16 bytes, 8-byte aligned payload):
 *     +0  size   payload bytes
 *     +4  prev   arena offset of the previous block (0 = first)
 *     +8  next   arena offset of the next block     (0 = last)
 *     +12 flags  bit0 free
 */
#define HBLK_HDR 16u
#define HBLK_FREE 1u

typedef struct hblk {
  uint32_t size;
  uint32_t prev;
  uint32_t next;
  uint32_t flags;
} hblk;

static win32_heap g_heaps[WIN32_MAX_HEAPS];
static int g_heap_count;
static os_lock g_heap_lock;

/* ---- capload-agent (task-8): free-block payload watch (host only) --------
 * The first guest-heap corruption in the retail menu (host full walk) is a
 * write of garbage floats into a *freed* block's payload: the free-list links
 * at block+0x1F6260 read fnext=0xb9fe6bbb fprev=0xba0274be instead of the
 * allocator's values.  This watches ONE free block's two link dwords.  The
 * allocator is the only legitimate writer (heap_free_push / heap_free_unlink
 * update the expected values below); the dispatch loop calls
 * win32_heap_watch_check() before every guest basic block, so the first
 * mismatch names the last block executed by the observing thread.
 * Armed from host_main via SREC_HEAP_WATCH=<hex arena offset> (0 = off). */
uint32_t win32_heap_watch_off;
static uint32_t hw_exp0, hw_exp1;
static int hw_live, hw_reported;

/* TEMPORARY heap-cost measurement (mesh-fault load profile).  The level load
 * samples thread 0 at MCCDyn 0x1200987a (the instruction after its HeapAlloc
 * call) for 42% of the time, so these counters report the number of calls,
 * the block-list words the first-fit walk scanned, and the real host time the
 * shim spent inside alloc/free.  Without them "our allocator is the hot path"
 * is a guess. */
static unsigned long long hp_alloc_calls, hp_free_calls, hp_scan;
static unsigned long long hp_alloc_ticks, hp_free_ticks, hp_alloc_max;
static uint64_t hp_freq;

/* defined with the block helpers below */
static hblk *blk_at(cpu_t *c, win32_heap *h, uint32_t off);
static uint32_t *fb_link(cpu_t *c, win32_heap *h, uint32_t off, int prev);
static int fb_ok(win32_heap *h, uint32_t off);

static void hp_report(void) {
  /* perf-agent (task-14): this runs every 100k HeapAlloc calls and also walks
   * the whole guest heap via win32_heap_validate_all.  Skip it unless the
   * diagnostic block is on (host default ON; device marker srec_frame_diag;
   * fault-time validation is not affected).  The realloc/free-list fix is
   * untouched. */
  { extern int srec_frame_diag;
    if (!srec_frame_diag) return; }
  uint64_t f = hp_freq ? hp_freq : (hp_freq = os_perf_freq());
  unsigned long long ac = hp_alloc_calls, fc = hp_free_calls;
  unsigned long long aus = (unsigned long long)((double)hp_alloc_ticks * 1e6 /
                                                (double)f);
  unsigned long long fus = (unsigned long long)((double)hp_free_ticks * 1e6 /
                                                (double)f);
  unsigned long long amax = (unsigned long long)((double)hp_alloc_max * 1e6 /
                                                 (double)f);
  win32_logf("heapprof: alloc=%llu us=%llu avg_ns=%llu max_us=%llu scan_per_call=%llu | free=%llu us=%llu",
             ac, aus, ac ? aus * 1000ull / ac : 0ull, amax,
             ac ? hp_scan / ac : 0ull, fc, fus);
  {
    extern int win32_heap_validate_all(void *cpu, const char *why);
    win32_heap_validate_all(win32_cpu, "every-100k");
  }
}

/* capload-agent (task-8): when the validator names a corrupt block, also dump
 * its arena neighbourhood (the block that ends right before it and the raw
 * dwords there).  A corruption of block+X while block X-1 is a guest
 * allocation means X-1 overflowed; the values name the writer. */
static void heap_dump_neighbour(cpu_t *c, win32_heap *h, uint32_t fo) {
  uint32_t off = h->first, prev = 0, n = 0;
  int i;
  if (!fo || fo < 0x40u || fo + 0x40u > h->brk) return;
  while (off && off != fo && n < 400000u) {
    prev = off;
    off = blk_at(c, h, off)->next;
    n++;
  }
  if (off == fo && prev) {
    hblk *pb = blk_at(c, h, prev);
    win32_logf("heap-validate: block before %x: off=%x size=%x prev=%x "
               "next=%x flags=%x user=%x ends=%x", (unsigned)fo,
               (unsigned)prev, (unsigned)pb->size, (unsigned)pb->prev,
               (unsigned)pb->next, (unsigned)pb->flags,
               (unsigned)(h->base + prev + HBLK_HDR),
               (unsigned)(prev + HBLK_HDR + pb->size));
  } else {
    win32_logf("heap-validate: no arena predecessor of %x found (walk n=%u)",
               (unsigned)fo, (unsigned)n);
  }
  {
    uint32_t *w = (uint32_t *)(void *)(c->mem + h->base + fo - 0x20u);
    win32_logf("heap-validate: raw before %x:", (unsigned)fo);
    for (i = 0; i < 8; i++) win32_logf(" %x", (unsigned)w[i]);
    w = (uint32_t *)(void *)(c->mem + h->base + fo);
    win32_logf("heap-validate: raw at %x:", (unsigned)fo);
    for (i = 0; i < 12; i++) win32_logf(" %x", (unsigned)w[i]);
  }
}

/* Heap arena validator (mesh-fault round): walks the arena list and the free
 * list and checks bounds, linkage, sizes and the bump/tail invariants.  Called
 * at every 100k-allocation report and just before the unmapped-dispatch dump,
 * so the new allocator is either proven clean or named as the corruptor. */
int win32_heap_validate_all(void *cpu_p, const char *why) {
  cpu_t *c = (cpu_t *)cpu_p;
  int ok = 1;
  int hi;
  if (!c) return -1;                     /* no cpu yet: nothing to check */
  for (hi = 0; hi < WIN32_MAX_HEAPS; hi++) {
    win32_heap *h = &g_heaps[hi];
    uint32_t off, prev = 0, last = 0, n = 0;
    uint32_t fo, fp = 0, fn = 0;
    if (!h->used) continue;
    off = h->first;
    while (off) {
      hblk *b;
      if ((uint64_t)off + HBLK_HDR > h->size ||
          (uint64_t)off + HBLK_HDR > h->brk) { ok = 0; break; }
      b = blk_at(c, h, off);
      if ((uint64_t)off + HBLK_HDR + b->size > h->brk ||
          (uint64_t)off + HBLK_HDR + b->size > h->size) {
        if (why && why[0] == 'f')
          win32_logf("heap-validate: heap%d arena size out of range at off=%x "
                     "(prev=%x size=%x next=%x flags=%x)", hi,
                     (unsigned)off, (unsigned)b->prev, (unsigned)b->size,
                     (unsigned)b->next, (unsigned)b->flags);
        ok = 0; break;
      }
      if (b->prev != prev) {
        if (why && why[0] == 'f')
          win32_logf("heap-validate: heap%d arena prev bad at off=%x: "
                     "prev=%x expected=%x size=%x next=%x flags=%x", hi,
                     (unsigned)off, (unsigned)b->prev, (unsigned)prev,
                     (unsigned)b->size, (unsigned)b->next,
                     (unsigned)b->flags);
        ok = 0; break;
      }
      last = off;
      prev = off;
      off = b->next;
      if (++n > 4000000u) { ok = 0; break; }
    }
    if (ok) {
      hblk *lb = last ? blk_at(c, h, last) : 0;
      if (last == 0) {
        if (h->brk != 0 || h->first != 0 || h->tail != 0) ok = 0;
      } else if (h->tail != last ||
                 (uint64_t)last + HBLK_HDR + lb->size != h->brk) {
        ok = 0;
      }
    }
    if (ok) {
      fo = h->first_free;
      while (fo) {
        hblk *fb;
        if (!fb_ok(h, fo)) {
          win32_logf("heap-validate: heap%d free-list wild fo=0x%x "
                     "(prev=0x%x)", hi, (unsigned)fo, (unsigned)fp);
          if (fp) heap_dump_neighbour(c, h, fp);
          ok = 0; break;
        }
        if ((uint64_t)fo + HBLK_HDR > h->brk) { ok = 0; break; }
        fb = blk_at(c, h, fo);
        if (!(fb->flags & HBLK_FREE)) {
          win32_logf("heap-validate: heap%d free-list block 0x%x not free "
                     "(flags=0x%x)", hi, (unsigned)fo, (unsigned)fb->flags);
          heap_dump_neighbour(c, h, fo);
          ok = 0; break;
        }
        if (*fb_link(c, h, fo, 1) != fp) {
          win32_logf("heap-validate: heap%d free-list block 0x%x fprev=0x%x "
                     "expect=0x%x", hi, (unsigned)fo,
                     (unsigned)*fb_link(c, h, fo, 1), (unsigned)fp);
          heap_dump_neighbour(c, h, fo);
          ok = 0; break;
        }
        fp = fo;
        fo = *fb_link(c, h, fo, 0);
        if (!fb_ok(h, fo)) {
          win32_logf("heap-validate: heap%d free-list block 0x%x fnext=0x%x "
                     "(wild)", hi, (unsigned)fp, (unsigned)fo);
          heap_dump_neighbour(c, h, fp);
          ok = 0; break;
        }
        if (++fn > n) { ok = 0; break; }
      }
    }
    win32_logf("heap-validate[%s] heap%d: %s blocks=%u free=%u brk=%x tail=%x brk_used=%x",
               why ? why : "?", hi, ok ? "PASS" : "FAIL", n, fn,
               (unsigned)h->brk, (unsigned)h->tail, (unsigned)h->size);
  }
  return ok;
}

static hblk *blk_at(cpu_t *c, win32_heap *h, uint32_t off) {
  return (hblk *)(void *)(c->mem + h->base + off);
}
static uint32_t align8(uint32_t v) { return (v + 7u) & ~7u; }
/* A plausible free-block offset: a block header + its two link dwords fit
 * inside the committed arena.  Used to stop a corrupted free list (guest
 * overflow / write-after-free into a freed block's link fields) from
 * dereferencing a wild offset in the allocator. */
static int fb_ok(win32_heap *h, uint32_t off) {
  if (!off) return 1;
  if (off < HBLK_HDR) return 0;
  if ((uint64_t)off + HBLK_HDR + 8u > h->brk) return 0;
  if ((uint64_t)off + HBLK_HDR + 8u > h->size) return 0;
  return 1;
}

/* Free-block list.  A free block's payload cannot hold guest data, so the two
 * dwords at the start of the payload are this block's fnext/fprev.  The
 * allocator only ever walks *free* blocks; the arena list is kept only for
 * coalescing.  Without this the first-fit walk scanned every live block (the
 * level load measured ~76 000 headers and 170 us per allocation: 85 s of
 * 120 s wall, see docs/evidence/level_render.md). */
static uint32_t *fb_link(cpu_t *c, win32_heap *h, uint32_t off, int prev) {
  return (uint32_t *)(void *)(c->mem + h->base + off + HBLK_HDR +
                              (prev ? 4u : 0u));
}
static void heap_free_push(cpu_t *c, win32_heap *h, uint32_t off) {
  uint32_t old = h->first_free;
  *fb_link(c, h, off, 0) = old;
  *fb_link(c, h, off, 1) = 0;
  if (old) *fb_link(c, h, old, 1) = off;
  h->first_free = off;
  /* capload-agent: keep the watch's expected link values in sync */
  if (win32_heap_watch_off && h == &g_heaps[0]) {
    if (off == win32_heap_watch_off) { hw_exp0 = old; hw_exp1 = 0u; hw_live = 1; }
    else if (old == win32_heap_watch_off) { hw_exp1 = off; }
  }
}
static void heap_free_unlink(cpu_t *c, win32_heap *h, uint32_t off) {
  uint32_t fn = *fb_link(c, h, off, 0);
  uint32_t fp = *fb_link(c, h, off, 1);
  if (!fb_ok(h, fn) || !fb_ok(h, fp)) {
    /* The free list has been overwritten (guest write-after-free / overflow
     * into a freed block's link dwords).  Name the values and drop the free
     * list instead of writing through a wild pointer (the bump path keeps
     * the allocator alive; freed blocks simply leak). */
    win32_logf("heap: free-list unlink corrupt: heap base=0x%x off=0x%x "
               "fnext=0x%x fprev=0x%x - free list reset",
               (unsigned)h->base, (unsigned)off, (unsigned)fn, (unsigned)fp);
    h->first_free = 0;
    return;
  }
  if (fp) *fb_link(c, h, fp, 0) = fn;
  else h->first_free = fn;
  if (fn) *fb_link(c, h, fn, 1) = fp;
  /* capload-agent: keep the watch's expected link values in sync */
  if (win32_heap_watch_off && h == &g_heaps[0]) {
    if (off == win32_heap_watch_off) hw_live = 0;
    else if (fp == win32_heap_watch_off) hw_exp0 = fn;
    else if (fn == win32_heap_watch_off) hw_exp1 = fp;
  }
}

void win32_heap_init(cpu_t *cpu, uint32_t heap_base, uint32_t heap_size) {
  memset(g_heaps, 0, sizeof g_heaps);
  os_lock_init(&g_heap_lock);
  g_heap_count = 1;
  g_heaps[0].base = heap_base;
  g_heaps[0].size = heap_size;
  g_heaps[0].first = 0;
  g_heaps[0].tail = 0;
  g_heaps[0].brk = 0;
  g_heaps[0].first_free = 0;
  g_heaps[0].used = 1;
  g_heaps[0].process_heap = 1;
  (void)cpu;
}

static uint32_t heap_alloc_in(cpu_t *c, win32_heap *h, uint32_t bytes, int zero) {
  uint32_t need = align8(bytes ? bytes : 1u);
  uint32_t fo = h->first_free;
  /* first fit over the free list only (in-use blocks are never visited) */
  while (fo) {
    hblk *b;
    uint32_t fnext;
    if (!fb_ok(h, fo)) {
      win32_logf("heap: free-list head/next wild: heap base=0x%x fo=0x%x "
                 "(alloc %u) - using bump", (unsigned)h->base, (unsigned)fo,
                 (unsigned)bytes);
      break;
    }
    b = blk_at(c, h, fo);
    fnext = *fb_link(c, h, fo, 0);
    hp_scan++;                       /* TEMPORARY heap-cost measurement */
    if (b->size >= need) {
      uint32_t fprev = *fb_link(c, h, fo, 1);
      if (!fb_ok(h, fnext) || !fb_ok(h, fprev)) {
        win32_logf("heap: free-list links corrupt: heap base=0x%x fo=0x%x "
                   "fnext=0x%x fprev=0x%x (alloc %u) - using bump",
                   (unsigned)h->base, (unsigned)fo, (unsigned)fnext,
                   (unsigned)fprev, (unsigned)bytes);
        break;
      }
      heap_free_unlink(c, h, fo);
      if (b->size >= need + HBLK_HDR + 8u) {
        uint32_t rest = fo + HBLK_HDR + need;
        hblk *nb = blk_at(c, h, rest);
        nb->size = b->size - need - HBLK_HDR;
        nb->prev = fo;
        nb->next = b->next;
        nb->flags = HBLK_FREE;
        if (b->next) blk_at(c, h, b->next)->prev = rest;
        b->next = rest;
        b->size = need;
        if (!nb->next) h->tail = rest;   /* the remainder is now the last block */
        heap_free_push(c, h, rest);
      }
      b->flags = 0;
      {
        uint32_t user = h->base + fo + HBLK_HDR;
        if (zero && g_range(c, user, need)) memset(c->mem + user, 0, need);
        return user;
      }
    }
    fo = fnext;
  }
  /* carve from the bump pointer; the tail offset makes this O(1) */
  if (h->brk + HBLK_HDR + need > h->size) {
    os_tlsdata()->last_error = ERROR_NOT_ENOUGH_MEMORY;
    return 0;
  }
  uint32_t noff = h->brk;
  hblk *nb = blk_at(c, h, noff);
  nb->size = need;
  nb->next = 0;
  nb->flags = 0;
  if (h->tail) {
    blk_at(c, h, h->tail)->next = noff;
    nb->prev = h->tail;
  } else {
    nb->prev = 0;
    h->first = noff;
  }
  h->tail = noff;
  h->brk = noff + HBLK_HDR + need;
  uint32_t user = h->base + noff + HBLK_HDR;
  if (zero && g_range(c, user, need)) memset(c->mem + user, 0, need);
  return user;
}

static int heap_blk_of(cpu_t *c, win32_heap *h, uint32_t p, uint32_t *off_out) {
  if (p < h->base + HBLK_HDR || p >= h->base + h->brk) return 0;
  uint32_t off = p - h->base - HBLK_HDR;
  if (off + HBLK_HDR > h->brk) return 0;
  hblk *b = blk_at(c, h, off);
  if (b->flags & 0x80000000u) return 0;   /* never valid */
  *off_out = off;
  return 1;
}

uint32_t win32_heap_alloc(cpu_t *c, int32_t heap, uint32_t bytes, int zero) {
  uint32_t r = 0;
  uint64_t tt0;
  if (heap < 0 || heap >= WIN32_MAX_HEAPS || !g_heaps[heap].used) {
    os_tlsdata()->last_error = ERROR_INVALID_HANDLE;
    return 0;
  }
  os_lock_enter(&g_heap_lock, INFINITE);
  tt0 = os_perf_counter();                 /* TEMPORARY heap-cost measurement */
  r = heap_alloc_in(c, &g_heaps[heap], bytes, zero);
  if (win32_heap_watch_off && heap == 0 && r) {
    uint32_t wl = g_heaps[0].base + win32_heap_watch_off;
    if (r + bytes + 0x40u >= wl && r <= wl + 0x200u)
      win32_logf("heap-watch: alloc ptr=%x size=%u (watched block %x) tid=%u",
                 (unsigned)r, (unsigned)bytes, (unsigned)wl,
                 (unsigned)srec_current_thread);
  }
  {
    uint64_t d = os_perf_counter() - tt0;
    hp_alloc_ticks += d;
    if (d > hp_alloc_max) hp_alloc_max = d;
  }
  os_lock_leave(&g_heap_lock);
  if ((++hp_alloc_calls % 100000ull) == 0ull) hp_report();
  return r;
}

int win32_heap_free(cpu_t *c, int32_t heap, uint32_t p) {
  uint32_t off;
  uint64_t tt0;
  if (heap < 0 || heap >= WIN32_MAX_HEAPS || !g_heaps[heap].used) return 0;
  if (!p) return 0;
  os_lock_enter(&g_heap_lock, INFINITE);
  win32_heap *h = &g_heaps[heap];
  tt0 = os_perf_counter();                 /* TEMPORARY heap-cost measurement */
  if (!heap_blk_of(c, h, p, &off)) { os_lock_leave(&g_heap_lock); return 0; }
  hblk *b = blk_at(c, h, off);
  if (b->flags & HBLK_FREE) { os_lock_leave(&g_heap_lock); return 0; }
  /* coalesce with the next block; a free neighbour is on the free list, so
   * unlink it before it is merged away */
  if (b->next) {
    uint32_t nxt = b->next;
    hblk *nb = blk_at(c, h, nxt);
    if (nb->flags & HBLK_FREE) {
      heap_free_unlink(c, h, nxt);
      b->size += HBLK_HDR + nb->size;
      b->next = nb->next;
      if (nb->next) blk_at(c, h, nb->next)->prev = off;
    }
  }
  /* coalesce with the previous block */
  if (b->prev) {
    uint32_t poff = b->prev;
    hblk *pb = blk_at(c, h, poff);
    if (pb->flags & HBLK_FREE) {
      heap_free_unlink(c, h, poff);
      pb->size += HBLK_HDR + b->size;
      pb->next = b->next;
      if (b->next) blk_at(c, h, b->next)->prev = poff;
      b = pb;
      off = poff;
    }
  }
  if (!b->next) h->tail = off;
  /* give trailing free space back to the bump pointer */
  if (!b->next && off + HBLK_HDR + b->size == h->brk) {
    if (win32_heap_watch_off && h == &g_heaps[0] &&
        off == win32_heap_watch_off) hw_live = 0;
    if (b->prev) blk_at(c, h, b->prev)->next = 0;
    else h->first = 0;
    h->tail = b->prev;
    h->brk = off;
  } else {
    b->flags |= HBLK_FREE;
    heap_free_push(c, h, off);
  }
  if (win32_heap_watch_off && h == &g_heaps[0] && p) {
    uint32_t wl = h->base + win32_heap_watch_off;
    if (p + 0x40u >= wl && p <= wl + 0x200u)
      win32_logf("heap-watch: free  ptr=%x size=%x (watched block %x) tid=%u",
                 (unsigned)p, (unsigned)b->size, (unsigned)wl,
                 (unsigned)srec_current_thread);
  }
  {                                        /* TEMPORARY heap-cost measurement */
    uint64_t d = os_perf_counter() - tt0;
    hp_free_ticks += d;
  }
  hp_free_calls++;
  os_lock_leave(&g_heap_lock);
  return 1;
}

/* capload-agent (task-8): called from the dispatch loop before every guest
 * basic block while SREC_HEAP_WATCH is armed.  Compares the watched free
 * block's payload links with the values the allocator last wrote; the first
 * mismatch is logged once (with the block header, the raw words and the last
 * blocks of the observing thread) and the watch disarms itself. */
int win32_heap_watch_check(cpu_t *c) {
  win32_heap *h;
  uint32_t a0, a1;
  if (!win32_heap_watch_off || !hw_live || hw_reported || !c || !c->mem)
    return 0;
  h = &g_heaps[0];
  if (win32_heap_watch_off + HBLK_HDR + 8u > h->brk) return 0;
  a0 = *fb_link(c, h, win32_heap_watch_off, 0);
  a1 = *fb_link(c, h, win32_heap_watch_off, 1);
  if (a0 != hw_exp0 || a1 != hw_exp1) {
    hblk *b = blk_at(c, h, win32_heap_watch_off);
    uint32_t *w = (uint32_t *)(void *)(c->mem + h->base + win32_heap_watch_off);
    int i;
    hw_reported = 1;
    hw_live = 0;
    win32_logf("heap-watch: FREE BLOCK OVERWRITTEN off=%x: fnext=%x fprev=%x "
               "(expected %x/%x) hdr: size=%x prev=%x next=%x flags=%x tid=%u",
               (unsigned)win32_heap_watch_off, (unsigned)a0, (unsigned)a1,
               (unsigned)hw_exp0, (unsigned)hw_exp1,
               (unsigned)b->size, (unsigned)b->prev, (unsigned)b->next,
               (unsigned)b->flags, (unsigned)srec_current_thread);
    for (i = 0; i < 12; i++)
      win32_logf("  heap-watch w+%02x=%x", i * 4, (unsigned)w[i]);
    {
      extern void srec_ttr_dump(unsigned tid, const char *tag);
      extern uint32_t srec_last_guest_pc;
      win32_logf("heap-watch: global last guest pc=%x",
                 (unsigned)srec_last_guest_pc);
      srec_ttr_dump((unsigned)srec_current_thread, "heap-watch");
    }
    return 1;
  }
  return 0;
}

int win32_heap_size(cpu_t *c, int32_t heap, uint32_t p, uint32_t *size) {
  uint32_t off;
  if (heap < 0 || heap >= WIN32_MAX_HEAPS || !g_heaps[heap].used) return 0;
  win32_heap *h = &g_heaps[heap];
  if (!heap_blk_of(c, h, p, &off)) return 0;
  hblk *b = blk_at(c, h, off);
  if (size) *size = b->size;
  return 1;
}

uint32_t win32_heap_realloc(cpu_t *c, int32_t heap, uint32_t p, uint32_t bytes) {
  uint32_t off, old;
  if (!p) return win32_heap_alloc(c, heap, bytes, 0);
  if (heap < 0 || heap >= WIN32_MAX_HEAPS || !g_heaps[heap].used) return 0;
  os_lock_enter(&g_heap_lock, INFINITE);
  win32_heap *h = &g_heaps[heap];
  if (!heap_blk_of(c, h, p, &off)) {
    os_lock_leave(&g_heap_lock);
    return 0;
  }
  hblk *b = blk_at(c, h, off);
  old = b->size;
  uint32_t need = align8(bytes ? bytes : 1u);
  if (need <= old) {
    /* shrink: split off the tail */
    if (old >= need + HBLK_HDR + 8u) {
      uint32_t rest = off + HBLK_HDR + need;
      hblk *nb = blk_at(c, h, rest);
      nb->size = old - need - HBLK_HDR;
      nb->prev = off;
      nb->next = b->next;
      nb->flags = HBLK_FREE;
      if (!b->next) h->tail = rest;          /* the tail moved to `rest` */
      if (b->next) blk_at(c, h, b->next)->prev = rest;
      b->next = rest;
      b->size = need;
      /* capload-agent (task-8): the split-off tail is a free block and must be
       * on the free list (the allocator's first-fit walks the free list only;
       * without this push the tail was free in the arena but invisible until a
       * neighbour free coalesced it). */
      heap_free_push(c, h, rest);
    }
    os_lock_leave(&g_heap_lock);
    return p;
  }
  /* grow in place when the next block is free and large enough */
  if (b->next) {
    uint32_t nxt = b->next;
    hblk *nb = blk_at(c, h, nxt);
    if ((nb->flags & HBLK_FREE) && old + HBLK_HDR + nb->size >= need) {
      uint32_t total = old + HBLK_HDR + nb->size;
      /* capload-agent (task-8): nb is on the free list.  It is being absorbed
       * (or shrunk to the tail `rb`), so it MUST be unlinked first: leaving
       * the node on the free list made the allocator treat the grown block's
       * payload as a free block later (first-fit returned overlapping memory /
       * wild fnext-fprev = the "free-list corruption" seen all over the
       * retail/menu path on host and device). */
      heap_free_unlink(c, h, nxt);
      b->next = nb->next;
      if (nb->next) blk_at(c, h, nb->next)->prev = off;
      if (total >= need + HBLK_HDR + 8u) {
        uint32_t rest = off + HBLK_HDR + need;
        hblk *rb = blk_at(c, h, rest);
        rb->size = total - need - HBLK_HDR;
        rb->prev = off;
        rb->next = b->next;
        rb->flags = HBLK_FREE;
        if (!b->next) h->tail = rest;        /* the tail moved to `rest` */
        if (b->next) blk_at(c, h, b->next)->prev = rest;
        b->next = rest;
        b->size = need;
        heap_free_push(c, h, rest);
      } else {
        b->size = total;
        if (!b->next) h->tail = off;         /* absorbed the old tail */
      }
      os_lock_leave(&g_heap_lock);
      return p;
    }
  }
  os_lock_leave(&g_heap_lock);
  /* move */
  uint32_t np = win32_heap_alloc(c, heap, bytes, 0);
  if (!np) return 0;
  uint32_t copy = old < bytes ? old : bytes;
  if (g_range(c, np, copy) && g_range(c, p, copy))
    memcpy(c->mem + np, c->mem + p, copy);
  win32_heap_free(c, heap, p);
  return np;
}

/* ====================================================================== */
/* 5. Guest virtual memory                                                */
/* ====================================================================== */
static win32_va g_va[WIN32_MAX_VA];
static int g_va_n;
static os_lock g_va_lock;

static uint32_t page_up(uint32_t v) { return (v + 0xFFFu) & ~0xFFFu; }
/* Windows reports one state per region: MEM_COMMIT, MEM_RESERVE or MEM_FREE. */
static uint32_t va_state_of(uint32_t type) {
  if (type & MEM_COMMIT) return MEM_COMMIT;
  if (type & MEM_RESERVE) return MEM_RESERVE;
  return MEM_COMMIT;
}

static void va_sort(void) {
  for (int i = 1; i < g_va_n; i++) {
    win32_va key = g_va[i];
    int j = i - 1;
    while (j >= 0 && g_va[j].base > key.base) { g_va[j + 1] = g_va[j]; j--; }
    g_va[j + 1] = key;
  }
}

static void va_coalesce(void) {
  int w = 0;
  for (int i = 0; i < g_va_n; i++) {
    if (w > 0 && (g_va[w - 1].state == MEM_FREE) && (g_va[i].state == MEM_FREE) &&
        g_va[w - 1].base + g_va[w - 1].size == g_va[i].base) {
      g_va[w - 1].size += g_va[i].size;
    } else {
      g_va[w++] = g_va[i];
    }
  }
  g_va_n = w;
}

static int va_insert(uint32_t base, uint32_t size, uint32_t state, uint32_t protect) {
  if (g_va_n >= WIN32_MAX_VA) return 0;
  g_va[g_va_n].base = base;
  g_va[g_va_n].size = size;
  g_va[g_va_n].state = state;
  g_va[g_va_n].protect = protect;
  g_va_n++;
  va_sort();
  return 1;
}

uint32_t win32_va_alloc(cpu_t *c, uint32_t addr, uint32_t size,
                        uint32_t type, uint32_t protect) {
  uint32_t want = page_up(size ? size : 1u);
  uint32_t got = 0;
  if (!win32_va_lo || !win32_va_hi) return 0;
  os_lock_enter(&g_va_lock, INFINITE);
  if (addr) {
    /* exact placement: the whole range must be free */
    uint32_t a = addr & ~0xFFFu;
    int ok = 1;
    for (int i = 0; i < g_va_n; i++) {
      uint32_t s = g_va[i].base, e = g_va[i].base + g_va[i].size;
      if (g_va[i].state == MEM_FREE) continue;
      if (a < e && (a + want) > s) { ok = 0; break; }
    }
    if (ok && a >= win32_va_lo && a + want <= win32_va_hi) {
      /* carve a hole by inserting, then rewrite the range as allocated */
      if (va_insert(a, want, va_state_of(type), protect)) {
        got = a;
        /* the insert may overlap earlier FREE entries; clamp them */
        for (int i = 0; i < g_va_n; i++) {
          if (g_va[i].state != MEM_FREE) continue;
          uint32_t s = g_va[i].base, e = g_va[i].base + g_va[i].size;
          if (e <= a || s >= a + want) continue;
          if (s < a && e > a + want) {
            /* split the free region around the allocation */
            uint32_t olde = e;
            g_va[i].size = a - s;
            va_insert(a + want, olde - (a + want), MEM_FREE, 0);
          } else if (s < a) {
            g_va[i].size = a - s;
          } else if (e > a + want) {
            g_va[i].base = a + want;
            g_va[i].size = e - (a + want);
          } else {
            g_va[i].state = MEM_FREE;
            g_va[i].size = 0;
          }
        }
        va_sort();
      }
    }
  } else {
    /* first fit upward */
    uint32_t cur = win32_va_lo;
    for (int i = 0; i < g_va_n && !got; i++) {
      if (g_va[i].state != MEM_FREE) {
        uint32_t e = g_va[i].base + g_va[i].size;
        if (e > cur) cur = e;
        continue;
      }
      uint32_t s = g_va[i].base;
      if (s > cur && s - cur >= want) {
        got = cur;
      }
      uint32_t e = s + g_va[i].size;
      if (e > cur) cur = e;
    }
    if (!got && win32_va_hi - cur >= want) got = cur;
    if (got) {
      /* split the free entry that contains `got` */
      int placed = 0;
      for (int i = 0; i < g_va_n; i++) {
        if (g_va[i].state != MEM_FREE) continue;
        uint32_t s = g_va[i].base, e = s + g_va[i].size;
        if (got < s || got + want > e) continue;
        if (got == s && got + want == e) {
          g_va[i].state = va_state_of(type);
          g_va[i].protect = protect;
        } else if (got == s) {
          g_va[i].base = got + want;
          g_va[i].size = e - (got + want);
          va_insert(got, want, va_state_of(type), protect);
        } else if (got + want == e) {
          g_va[i].size = got - s;
          va_insert(got, want, va_state_of(type), protect);
        } else {
          g_va[i].size = got - s;
          va_insert(got, want, va_state_of(type), protect);
          va_insert(got + want, e - (got + want), MEM_FREE, 0);
        }
        placed = 1;
        break;
      }
      if (!placed) {
        if (va_insert(got, want, va_state_of(type), protect)) {
          /* ok */
        } else {
          got = 0;
        }
      }
    }
  }
  /* zero freshly committed memory so the guest never observes host garbage */
  if (got && (type & MEM_COMMIT) && g_range(c, got, want)) memset(c->mem + got, 0, want);
  os_lock_leave(&g_va_lock);
  if (!got) os_tlsdata()->last_error = ERROR_NOT_ENOUGH_MEMORY;
  return got;
}

int win32_va_free(cpu_t *c, uint32_t addr, uint32_t size, uint32_t type) {
  int found = 0;
  (void)c;
  os_lock_enter(&g_va_lock, INFINITE);
  for (int i = 0; i < g_va_n; i++) {
    if (g_va[i].state == MEM_FREE) continue;
    if (g_va[i].base == addr) {
      if (type & MEM_RELEASE) {
        g_va[i].state = MEM_FREE;
        g_va[i].protect = 0;
      } else {
        g_va[i].state = MEM_RESERVE;
        g_va[i].protect = 0;
      }
      found = 1;
      break;
    }
  }
  if (!found && (type & MEM_RELEASE)) {
    /* release whole range, walking entries */
    uint32_t end = addr + page_up(size ? size : 1u);
    for (int i = 0; i < g_va_n; i++) {
      if (g_va[i].state == MEM_FREE) continue;
      uint32_t s = g_va[i].base, e = s + g_va[i].size;
      if (s >= addr && e <= end) { g_va[i].state = MEM_FREE; g_va[i].protect = 0; found = 1; }
    }
  }
  va_coalesce();
  os_lock_leave(&g_va_lock);
  return found;
}

int win32_va_query(cpu_t *c, uint32_t addr, win32_va *out) {
  int found = 0;
  (void)c;
  os_lock_enter(&g_va_lock, INFINITE);
  for (int i = 0; i < g_va_n; i++) {
    uint32_t s = g_va[i].base, e = s + g_va[i].size;
    if (addr >= s && addr < e) { *out = g_va[i]; found = 1; break; }
  }
  os_lock_leave(&g_va_lock);
  if (!found) {
    if (addr >= win32_va_lo && addr < win32_va_hi) {
      out->base = win32_va_lo;
      out->size = win32_va_hi - win32_va_lo;
      out->state = MEM_FREE;
      out->protect = 0;
      found = 1;
    }
  }
  return found;
}

/* ====================================================================== */
/* 6. Path mapping                                                        */
/* ====================================================================== */
/* The guest sees a Windows drive whose root is `g_root` on the host:
 *
 *   guest "C:\\"                        -> <root>
 *   guest "Sbz1\\GameData\\x.dat"       -> <root>/<cwd>/Sbz1/GameData/x.dat
 *   guest "C:\\Sbz1\\x.dat"             -> <root>/Sbz1/x.dat
 *   guest "..\\other.dat"               -> <root>/<cwd parent>/other.dat
 *
 * with "" as root the mapping is identity relative to the host working
 * directory, which is what the host unit test uses.
 */
static char g_root[WIN32_PATH];
static char g_cwd[WIN32_PATH];

const char *win32_get_root(void) { return g_root; }
const char *win32_get_cwd(void) { return g_cwd; }

void win32_init_paths(void) {
  g_root[0] = 0;
  g_cwd[0] = 0;
}

void win32_set_root(const char *host_root) {
  unsigned n = win32_strlcpy(g_root, host_root ? host_root : "", sizeof g_root);
  while (n && (g_root[n - 1] == '/' || g_root[n - 1] == '\\')) g_root[--n] = 0;
}

/* Normalise a slash-separated path: collapse "//", drop ".", resolve "..",
 * strip trailing slashes.  *abs_out reports whether it started with '/'. */
static void norm_path(const char *src, int *abs_out, char *out, unsigned cap) {
  unsigned n = 0;
  const char *p = src;
  int abs = 0;
  out[0] = 0;
  if (!cap) return;
  if (*p == '/') { abs = 1; p++; }
  while (*p) {
    while (*p == '/') p++;
    if (!*p) break;
    const char *s = p;
    while (*p && *p != '/') p++;
    unsigned len = (unsigned)(p - s);
    if (len == 1 && s[0] == '.') continue;
    if (len == 2 && s[0] == '.' && s[1] == '.') {
      if (n) {
        while (n && out[n - 1] != '/') n--;
        if (n) n--;
        out[n] = 0;
      } else if (!abs && n + 3 < cap) {
        if (n) out[n++] = '/';
        out[n++] = '.';
        out[n++] = '.';
        out[n] = 0;
      }
      continue;
    }
    if (n + len + 2 >= cap) break;
    if (n) out[n++] = '/';
    memcpy(out + n, s, len);
    n += len;
    out[n] = 0;
  }
  if (abs_out) *abs_out = abs;
}

int win32_map_path(cpu_t *cpu, const char *guest_path, char *out, unsigned cap) {
  char p[WIN32_PATH], joined[WIN32_PATH], norm[WIN32_PATH];
  int abs;
  (void)cpu;
  if (!guest_path) guest_path = "";
  win32_strlcpy(p, guest_path, sizeof p);
  for (unsigned i = 0; p[i]; i++)
    if (p[i] == '\\') p[i] = '/';
  if (p[0] && p[1] == ':') memmove(p, p + 2, strlen(p + 2) + 1);
  if (p[0] == '/') {
    norm_path(p, &abs, norm, sizeof norm);
  } else {
    /* relative: prefix the virtual current directory */
    unsigned n = win32_strlcpy(joined, g_cwd, sizeof joined);
    if (n && p[0]) { joined[n++] = '/'; joined[n] = 0; }
    win32_strlcpy(joined + n, p, sizeof joined - n);
    norm_path(joined, &abs, norm, sizeof norm);
  }
  (void)abs;
  unsigned n = win32_strlcpy(out, g_root, cap);
  if (norm[0]) {
    if (n) {
      if (n + 1 >= cap) return 0;
      out[n++] = '/';
      out[n] = 0;
    }
    win32_strlcpy(out + n, norm, cap - n);
  }
  if (!out[0]) win32_strlcpy(out, ".", cap);
  return 1;
}

int win32_map_path_g(cpu_t *cpu, uint32_t addr, char *out, unsigned cap) {
  char buf[WIN32_PATH];
  g_strcpy_out(cpu, addr, buf, sizeof buf);
  return win32_map_path(cpu, buf, out, cap);
}

int win32_set_cwd(const char *guest_path) {
  char p[WIN32_PATH], norm[WIN32_PATH];
  int abs = 0;
  win32_strlcpy(p, guest_path ? guest_path : "", sizeof p);
  for (unsigned i = 0; p[i]; i++) if (p[i] == '\\') p[i] = '/';
  if (p[0] && p[1] == ':') memmove(p, p + 2, strlen(p + 2) + 1);
  norm_path(p, &abs, norm, sizeof norm);
  win32_strlcpy(g_cwd, norm, sizeof g_cwd);
  return 1;
}

/* Make sure the parent directory of a host path exists (ports the layout the
 * original installer created, which the game then assumes). */
static void ensure_parent_dir(const char *host_path) {
  char tmp[WIN32_PATH];
  unsigned n = win32_strlcpy(tmp, host_path, sizeof tmp);
  while (n && tmp[n - 1] != '/' && tmp[n - 1] != '\\') n--;
  if (!n) return;
  tmp[n - 1] = 0;
  if (tmp[0]) os_mkdir_p(tmp);
}

/* ====================================================================== */
/* 7. Registry hive                                                       */
/* ====================================================================== */
#define REG_MAX_KEYS 256
#define REG_KEY_PATH 256
#define REG_MAX_VALUES 512
#define REG_NAME_MAX 128
#define REG_DATA_MAX 2048
#define REG_FILE_NAME "win32_registry.ini"

typedef struct {
  int used;
  char path[REG_KEY_PATH];
} reg_key_t;

typedef struct {
  int used;
  int key;
  char name[REG_NAME_MAX];
  uint32_t type;
  uint32_t size;
  unsigned char data[REG_DATA_MAX];
} reg_value_t;

static reg_key_t g_rkeys[REG_MAX_KEYS];
static reg_value_t g_rvalues[REG_MAX_VALUES];
static os_lock g_reg_lock;
static int g_reg_loaded;

static void reg_clear(void) {
  memset(g_rkeys, 0, sizeof g_rkeys);
  memset(g_rvalues, 0, sizeof g_rvalues);
  win32_strlcpy(g_rkeys[0].path, "", REG_KEY_PATH);
  g_rkeys[0].used = 1;          /* the hive root "" always exists */
}

/* ---- tiny hex codec for the on-disk hive ---- */
static void hex_enc(const unsigned char *src, uint32_t n, char *dst, unsigned cap) {
  static const char *d = "0123456789abcdef";
  unsigned o = 0;
  for (uint32_t i = 0; i < n && o + 2 < cap; i++) {
    dst[o++] = d[src[i] >> 4];
    dst[o++] = d[src[i] & 15];
  }
  dst[o] = 0;
}
static int hex_nib(char c) {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'a' && c <= 'f') return c - 'a' + 10;
  if (c >= 'A' && c <= 'F') return c - 'A' + 10;
  return -1;
}
static uint32_t hex_dec(const char *src, unsigned char *dst, uint32_t cap) {
  uint32_t n = 0;
  while (src[0] && src[1] && n < cap) {
    int hi = hex_nib(src[0]), lo = hex_nib(src[1]);
    if (hi < 0 || lo < 0) break;
    dst[n++] = (unsigned char)((hi << 4) | lo);
    src += 2;
  }
  return n;
}
static unsigned hex_len(const char *src) {
  unsigned n = 0;
  while (src[n]) n++;
  return n;
}

static void reg_save(void);
static void reg_load(void);

void win32_reg_init(void) {
  os_lock_init(&g_reg_lock);
  reg_clear();
  g_reg_loaded = 0;
}

void win32_reg_free(void) {
  reg_clear();
  g_reg_loaded = 0;
}

static int reg_find(const char *path) {
  for (int i = 0; i < REG_MAX_KEYS; i++)
    if (g_rkeys[i].used && win32_stricmp(g_rkeys[i].path, path) == 0) return i;
  return -1;
}

static int reg_find_value(int key, const char *name) {
  if (!name) name = "";
  for (int i = 0; i < REG_MAX_VALUES; i++) {
    if (!g_rvalues[i].used || g_rvalues[i].key != key) continue;
    if (win32_stricmp(g_rvalues[i].name, name) == 0) return i;
  }
  return -1;
}

/* Canonicalise a predefined-or-open key plus subkey into a hive path. */
int win32_reg_path(uint32_t hkey, const char *sub, char *out, unsigned cap) {
  char base[REG_KEY_PATH], norm[WIN32_PATH];
  int abs = 0;
  base[0] = 0;
  if (hkey == 0 || hkey >= 0x80000000u) {
    /* predefined root: every predefined hive is folded into one store */
    base[0] = 0;
  } else {
    const win32_handle *e = win32_handle_getc(hkey, HT_KEY);
    if (!e) return 0;
    win32_strlcpy(base, g_rkeys[e->value].path, sizeof base);
  }
  if (!sub || !sub[0]) {
    win32_strlcpy(out, base, cap);
    return 1;
  }
  {
    char tmp[WIN32_PATH];
    win32_strlcpy(tmp, sub, sizeof tmp);
    for (unsigned i = 0; tmp[i]; i++) if (tmp[i] == '\\') tmp[i] = '/';
    norm_path(tmp, &abs, norm, sizeof norm);
  }
  unsigned n = win32_strlcpy(out, base, cap);
  if (norm[0]) {
    if (n && n + 1 < cap) out[n++] = '/';
    win32_strlcpy(out + n, norm, cap - n);
  }
  return 1;
}

/* Create `path` and every missing parent. Returns the key index or -1. */
static int reg_create_path(const char *path) {
  int idx = reg_find(path);
  if (idx >= 0) return idx;
  char tmp[REG_KEY_PATH];
  unsigned n = win32_strlcpy(tmp, path, sizeof tmp);
  for (unsigned i = 0; i < n; i++) {
    if (tmp[i] != '/') continue;
    char save = tmp[i];
    tmp[i] = 0;
    if (tmp[0] && reg_find(tmp) < 0) {
      for (int k = 0; k < REG_MAX_KEYS; k++) {
        if (!g_rkeys[k].used) {
          g_rkeys[k].used = 1;
          win32_strlcpy(g_rkeys[k].path, tmp, REG_KEY_PATH);
          break;
        }
      }
    }
    tmp[i] = save;
  }
  idx = reg_find(path);
  if (idx >= 0) return idx;
  for (int k = 0; k < REG_MAX_KEYS; k++) {
    if (!g_rkeys[k].used) {
      g_rkeys[k].used = 1;
      win32_strlcpy(g_rkeys[k].path, path, REG_KEY_PATH);
      return k;
    }
  }
  return -1;
}

int win32_reg_open(const char *path, int create, int32_t *out_key) {
  int idx;
  if (!g_reg_loaded) { reg_load(); g_reg_loaded = 1; }
  os_lock_enter(&g_reg_lock, INFINITE);
  idx = reg_find(path);
  if (idx < 0 && create) idx = reg_create_path(path);
  os_lock_leave(&g_reg_lock);
  if (idx < 0) return create ? ERROR_NOT_ENOUGH_MEMORY : ERROR_FILE_NOT_FOUND;
  *out_key = idx;
  return ERROR_SUCCESS;
}

int win32_reg_query(int32_t key, const char *value, uint32_t *type,
                    void *data, uint32_t *size) {
  int vi;
  if (key < 0 || key >= REG_MAX_KEYS) return ERROR_INVALID_HANDLE;
  if (!g_reg_loaded) { reg_load(); g_reg_loaded = 1; }
  os_lock_enter(&g_reg_lock, INFINITE);
  vi = reg_find_value(key, value);
  if (vi < 0) { os_lock_leave(&g_reg_lock); return ERROR_FILE_NOT_FOUND; }
  reg_value_t *v = &g_rvalues[vi];
  if (type) *type = v->type;
  uint32_t avail = *size;
  uint32_t copy = v->size < avail ? v->size : avail;
  if (data && copy) memcpy(data, v->data, copy);
  *size = v->size;
  os_lock_leave(&g_reg_lock);
  return copy < v->size ? ERROR_MORE_DATA : ERROR_SUCCESS;
}

int win32_reg_set(int32_t key, const char *value, uint32_t type,
                  const void *data, uint32_t size) {
  int vi;
  if (key < 0 || key >= REG_MAX_KEYS) return ERROR_INVALID_HANDLE;
  if (!g_reg_loaded) { reg_load(); g_reg_loaded = 1; }
  if (size > REG_DATA_MAX) return ERROR_NOT_ENOUGH_MEMORY;
  if (!value) value = "";
  os_lock_enter(&g_reg_lock, INFINITE);
  vi = reg_find_value(key, value);
  if (vi < 0) {
    for (int i = 0; i < REG_MAX_VALUES; i++)
      if (!g_rvalues[i].used) { vi = i; break; }
    if (vi < 0) { os_lock_leave(&g_reg_lock); return ERROR_NOT_ENOUGH_MEMORY; }
    g_rvalues[vi].used = 1;
    g_rvalues[vi].key = key;
    win32_strlcpy(g_rvalues[vi].name, value, REG_NAME_MAX);
  }
  g_rvalues[vi].type = type;
  g_rvalues[vi].size = size;
  if (data && size) memcpy(g_rvalues[vi].data, data, size);
  os_lock_leave(&g_reg_lock);
  reg_save();
  return ERROR_SUCCESS;
}

int win32_reg_delete_value(int32_t key, const char *value) {
  int vi;
  if (!g_reg_loaded) { reg_load(); g_reg_loaded = 1; }
  os_lock_enter(&g_reg_lock, INFINITE);
  vi = reg_find_value(key, value);
  if (vi >= 0) { g_rvalues[vi].used = 0; }
  os_lock_leave(&g_reg_lock);
  if (vi < 0) return ERROR_FILE_NOT_FOUND;
  reg_save();
  return ERROR_SUCCESS;
}

int win32_reg_delete_key(const char *path) {
  char prefix[REG_KEY_PATH];
  unsigned n = win32_strlcpy(prefix, path, sizeof prefix);
  int found = 0;
  if (!g_reg_loaded) { reg_load(); g_reg_loaded = 1; }
  os_lock_enter(&g_reg_lock, INFINITE);
  for (int i = 0; i < REG_MAX_KEYS; i++) {
    if (!g_rkeys[i].used) continue;
    const char *p = g_rkeys[i].path;
    if (win32_stricmp(p, path) == 0 ||
        (n && win32_strnicmp(p, prefix, n) == 0 && p[n] == '/')) {
      for (int v = 0; v < REG_MAX_VALUES; v++)
        if (g_rvalues[v].used && g_rvalues[v].key == i) g_rvalues[v].used = 0;
      if (i != 0) g_rkeys[i].used = 0;
      found = 1;
    }
  }
  os_lock_leave(&g_reg_lock);
  if (!found) return ERROR_FILE_NOT_FOUND;
  reg_save();
  return ERROR_SUCCESS;
}

int win32_reg_enum_key(int32_t key, uint32_t index, char *name, uint32_t cap) {
  char prefix[REG_KEY_PATH];
  unsigned n, count = 0;
  if (key < 0 || key >= REG_MAX_KEYS) return ERROR_INVALID_HANDLE;
  if (!g_reg_loaded) { reg_load(); g_reg_loaded = 1; }
  n = win32_strlcpy(prefix, g_rkeys[key].path, sizeof prefix);
  for (int i = 0; i < REG_MAX_KEYS; i++) {
    const char *p;
    if (!g_rkeys[i].used || i == key) continue;
    p = g_rkeys[i].path;
    if (win32_strnicmp(p, prefix, n) != 0) continue;
    if (n && p[n] != '/') continue;
    if (!n && !p[0]) continue;
    if (count++ != index) continue;
    {
      const char *child = p + (n ? n + 1 : 0);
      unsigned k = 0;
      while (child[k] && child[k] != '/' && k + 1 < cap) { name[k] = child[k]; k++; }
      name[k] = 0;
    }
    return ERROR_SUCCESS;
  }
  return ERROR_NO_MORE_FILES;
}

int win32_reg_enum_value(int32_t key, uint32_t index, char *name, uint32_t cap,
                         uint32_t *type, void *data, uint32_t *size) {
  unsigned count = 0;
  if (key < 0 || key >= REG_MAX_KEYS) return ERROR_INVALID_HANDLE;
  if (!g_reg_loaded) { reg_load(); g_reg_loaded = 1; }
  for (int i = 0; i < REG_MAX_VALUES; i++) {
    if (!g_rvalues[i].used || g_rvalues[i].key != key) continue;
    if (count++ != index) continue;
    win32_strlcpy(name, g_rvalues[i].name, cap);
    if (type) *type = g_rvalues[i].type;
    if (size) {
      uint32_t copy = g_rvalues[i].size < *size ? g_rvalues[i].size : *size;
      if (data && copy) memcpy(data, g_rvalues[i].data, copy);
      *size = g_rvalues[i].size;
    }
    return ERROR_SUCCESS;
  }
  return ERROR_NO_MORE_FILES;
}

/* ---- persistence ------------------------------------------------------ */
static const char *reg_file_path(char *buf, unsigned cap) {
  const char *root = win32_get_root();
  if (root[0]) win32_format(buf, cap, "%s/" REG_FILE_NAME, root);
  else win32_strlcpy(buf, REG_FILE_NAME, cap);
  return buf;
}

/* Static scratch: a freestanding PE build has no CRT stack probe, so frames
 * must stay below one page.  reg_save/reg_load are serialised by g_reg_lock. */
static char reg_io_path[WIN32_PATH];
static char reg_io_hex[REG_DATA_MAX * 2 + 8];
static char reg_io_hexname[REG_NAME_MAX * 2 + 8];
static char reg_io_body[8192];
static char reg_io_buf[16384];
static char reg_io_line[REG_DATA_MAX * 2 + 64];

static void reg_save(void) {
  char *path = reg_io_path, *hex = reg_io_hex;
  char *hexname = reg_io_hexname, *body = reg_io_body;
  unsigned used = 0;
  os_file f;
  char *head = "ENCLAVE-REG 1\n";
  reg_file_path(path, WIN32_PATH);
  ensure_parent_dir(path);
  if (os_open(path, OS_WRITE | OS_CREATE | OS_TRUNC, &f) != 0) return;
  os_write(&f, head, (uint32_t)strlen(head), 0);
  for (int k = 0; k < REG_MAX_KEYS; k++) {
    if (!g_rkeys[k].used) continue;
    hex_enc((const unsigned char *)g_rkeys[k].path,
            (uint32_t)strlen(g_rkeys[k].path), hex, REG_DATA_MAX * 2 + 8);
    used = (unsigned)win32_format(body, 8192, "K %s\n", hex);
    os_write(&f, body, used, 0);
    for (int v = 0; v < REG_MAX_VALUES; v++) {
      if (!g_rvalues[v].used || g_rvalues[v].key != k) continue;
      hex_enc((const unsigned char *)g_rvalues[v].name,
              (uint32_t)strlen(g_rvalues[v].name), hexname, REG_NAME_MAX * 2 + 8);
      hex_enc(g_rvalues[v].data, g_rvalues[v].size, hex, REG_DATA_MAX * 2 + 8);
      used = (unsigned)win32_format(body, 8192, "V %u %s %s\n",
                                    (unsigned)g_rvalues[v].type, hexname, hex);
      os_write(&f, body, used, 0);
    }
  }
  os_close(&f);
}

static void reg_load(void) {
  char *path = reg_io_path, *buf = reg_io_buf, *line = reg_io_line;
  os_file f;
  uint32_t got = 0;
  unsigned ln = 0;
  int cur = 0;
  reg_clear();
  reg_file_path(path, WIN32_PATH);
  if (os_open(path, OS_READ, &f) != 0) return;
  os_read(&f, buf, 16383u, &got);
  os_close(&f);
  buf[got] = 0;
  for (uint32_t i = 0; i <= got; i++) {
    char c = i < got ? buf[i] : '\n';
    if (c != '\n' && c != '\r') {
      if (ln + 1 < 4160) line[ln++] = c;
      continue;
    }
    line[ln] = 0;
    ln = 0;
    if (line[0] == 'K' && line[1] == ' ') {
      char dec[REG_KEY_PATH];
      uint32_t n = hex_dec(line + 2, (unsigned char *)dec, sizeof dec - 1);
      dec[n] = 0;
      int idx = reg_create_path(dec);
      if (idx >= 0) cur = idx;
    } else if (line[0] == 'V' && line[1] == ' ') {
      char *p = line + 2;
      uint32_t type = 0;
      while (*p >= '0' && *p <= '9') { type = type * 10 + (uint32_t)(*p - '0'); p++; }
      while (*p == ' ') p++;
      char *namehex = p;
      while (*p && *p != ' ') p++;
      if (*p) *p++ = 0;
      char dec[REG_NAME_MAX];
      uint32_t n = hex_dec(namehex, (unsigned char *)dec, sizeof dec - 1);
      dec[n] = 0;
      unsigned char dat[REG_DATA_MAX];
      uint32_t dn = hex_dec(p, dat, sizeof dat);
      int vi = -1;
      for (int k = 0; k < REG_MAX_VALUES; k++)
        if (!g_rvalues[k].used) { vi = k; break; }
      if (vi >= 0) {
        g_rvalues[vi].used = 1;
        g_rvalues[vi].key = cur;
        win32_strlcpy(g_rvalues[vi].name, dec, REG_NAME_MAX);
        g_rvalues[vi].type = type;
        g_rvalues[vi].size = dn;
        memcpy(g_rvalues[vi].data, dat, dn);
      }
    }
  }
}

void win32_reg_flush(void) {
  if (!g_reg_loaded) return;
  reg_save();
}

/* ====================================================================== */
/* 8. Subsystem tables: files, find handles, mappings, sync objects       */
/* ====================================================================== */
#define WIN32_MAX_FILES 128
/* Extra diagnostics for the async file layer (set to 0 to silence). */
#define WIN32_FILE_DEBUG 1
typedef struct {
  int used;
  os_file f;
  char path[WIN32_PATH];
  int console;
  /* FILE_FLAG_OVERLAPPED: only then does lpOverlapped carry the file offset */
  int overlapped;
  /* the host refused write access, so the guest's writes are accepted and
   * dropped: it still sees a coherent writable file (see create_file_common) */
  int write_discard;
} win32_file_t;

#define WIN32_MAX_FINDS 8
typedef struct {
  int used;
  void *dir;
  char host_dir[WIN32_PATH];
  char mask[128];
  char name[MAX_PATH];
  uint32_t attr;
  uint64_t size;
  uint64_t mtime;
} win32_find_t;

#define WIN32_MAX_MAPS 16
typedef struct {
  int used;
  uint32_t base;
  uint32_t size;
  int rw;
  char path[WIN32_PATH];
} win32_map_t;

#define WIN32_MAX_EVENTS 64
typedef struct {
  int used;
  int manual;
  volatile int signalled;
} win32_event_t;

#define WIN32_MAX_MUTEXES 64
typedef struct {
  int used;
  os_lock lock;
  int owned;
} win32_mutex_t;

#define WIN32_MAX_CS 256
typedef struct {
  int used;
  uint32_t guest_addr;
  os_lock lock;
} win32_cs_t;

static win32_file_t g_files[WIN32_MAX_FILES];
static win32_find_t g_finds[WIN32_MAX_FINDS];
static win32_map_t g_maps[WIN32_MAX_MAPS];
static win32_event_t g_events[WIN32_MAX_EVENTS];
static win32_mutex_t g_mutexes[WIN32_MAX_MUTEXES];
static win32_cs_t g_cs[WIN32_MAX_CS];
static os_lock g_sync_lock;

static uint32_t g_std_handles[3];
static uint32_t g_str_cmdline, g_str_module, g_str_env, g_str_env_w;

/* ====================================================================== */
/* 9. Init / shutdown                                                     */
/* ====================================================================== */
static void default_window(uint32_t mem, uint32_t *lo, uint32_t *sz) {
  uint32_t a = mem & ~0xFFFFu;
  uint32_t heap = a / 8u;
  uint32_t base = a * 5u / 8u;
  if (heap > 64u * 1024u * 1024u) heap = 64u * 1024u * 1024u;
  if (heap < 8u * 1024u * 1024u) heap = 8u * 1024u * 1024u;
  if (base + heap > a) heap = (a > base) ? ((a - base) & ~0xFFFFu) : 0;
  *lo = base;
  *sz = heap;
}

void win32_init(cpu_t *cpu, uint32_t heap_base, uint32_t heap_size) {
  char saved_root[WIN32_PATH];
  uint32_t lo = 0, sz = 0;
  if (!cpu || !cpu->mem) return;
  if (g_initialised) win32_shutdown();
  win32_cpu = cpu;
  win32_mem = cpu->mem;
  win32_mem_size = cpu->mem_size;
  os_port_init();
  os_lock_init(&g_global_lock);
  os_lock_init(&g_va_lock);
  os_lock_init(&g_sync_lock);
  os_lock_init(&g_reg_lock);
  win32_handle_init();
  win32_reg_init();
  memset(g_files, 0, sizeof g_files);
  memset(g_finds, 0, sizeof g_finds);
  memset(g_maps, 0, sizeof g_maps);
  memset(g_events, 0, sizeof g_events);
  memset(g_mutexes, 0, sizeof g_mutexes);
  memset(g_cs, 0, sizeof g_cs);
  win32_ui_reset();
  g_va_n = 0;
  default_window(cpu->mem_size, &lo, &sz);
  if (!heap_base) heap_base = lo;
  if (!heap_size) heap_size = sz;
  if (heap_base >= cpu->mem_size) heap_base = cpu->mem_size / 2;
  if (heap_base + heap_size > cpu->mem_size)
    heap_size = (cpu->mem_size > heap_base)
                    ? ((cpu->mem_size - heap_base) & ~0xFFFu) : 0;
  win32_heap_init(cpu, heap_base, heap_size);
  win32_va_lo = (heap_base + heap_size + 0xFFFu) & ~0xFFFu;
  win32_va_hi = cpu->mem_size & ~0xFFFu;
  if (win32_va_lo > win32_va_hi) win32_va_lo = win32_va_hi;
  win32_strlcpy(saved_root, g_root, sizeof saved_root);
  win32_init_paths();
  win32_strlcpy(g_root, saved_root, sizeof g_root);
  g_std_handles[0] = win32_handle_alloc(HT_CONSOLE, 0, 0);
  g_std_handles[1] = win32_handle_alloc(HT_CONSOLE, 1, 0);
  g_std_handles[2] = win32_handle_alloc(HT_CONSOLE, 2, 0);
  g_str_cmdline = win32_heap_alloc(cpu, 0, 512, 1);
  g_str_module = win32_heap_alloc(cpu, 0, 512, 1);
  g_str_env = win32_heap_alloc(cpu, 0, 2048, 1);
  g_str_env_w = win32_heap_alloc(cpu, 0, 4096, 1);
  g_initialised = 1;
  win32_logf("win32: init mem=%uMB heap=[0x%08x,0x%08x) va=[0x%08x,0x%08x)",
             (unsigned)(cpu->mem_size >> 20), (unsigned)heap_base,
             (unsigned)(heap_base + heap_size), (unsigned)win32_va_lo,
             (unsigned)win32_va_hi);
}

void win32_set_memory_window(cpu_t *cpu, uint32_t lo, uint32_t hi) {
  uint32_t span;
  if (hi <= lo + 0x10000u) return;
  span = hi - lo;
  win32_heap_init(cpu, lo, (span / 4u) & ~0xFFFu);
  win32_va_lo = (lo + ((span / 4u) & ~0xFFFu) + 0xFFFu) & ~0xFFFu;
  win32_va_hi = hi & ~0xFFFu;
}

void win32_flush(void) { win32_reg_flush(); }

void win32_shutdown(void) {
  win32_reg_flush();
  for (int i = 0; i < WIN32_MAX_FILES; i++) {
    if (g_files[i].used && !g_files[i].console) os_close(&g_files[i].f);
    g_files[i].used = 0;
  }
  for (int i = 0; i < WIN32_MAX_FINDS; i++) {
    if (g_finds[i].used && g_finds[i].dir) os_closedir(g_finds[i].dir);
    g_finds[i].used = 0;
  }
  for (int i = 0; i < WIN32_HANDLE_COUNT; i++) g_handles[i].type = HT_FREE;
  g_initialised = 0;
}

/* ---- DWORD error helper ---- */
static uint32_t err(uint32_t code) {
  os_tlsdata()->last_error = code;
  return 0;
}

/* ====================================================================== */
/* 9b. Heap census (round 2026-11-28: naming the device loading stall)     */
/* ====================================================================== */
/* Temporary probe: does the load wait for the 256 MiB guest heap, or is
 * this normal allocation churn while the loader builds something?  The
 * counters are atomic because two guest threads allocate concurrently, and
 * the log lines are budgeted (40 detail lines per run, then every 65536th
 * call, plus one report every ~5 s from the frame loop) so logcat writes
 * cannot change the schedule being measured.  Remove when the stall is
 * named.  Evidence: port/docs/evidence/round_heap_probe.md.
 */
static volatile uint32_t g_hp_alloc_calls, g_hp_alloc_fails;
static volatile uint32_t g_hp_alloc_bytes, g_hp_alloc_max;
static volatile uint32_t g_hp_free_calls, g_hp_realloc_calls;
static volatile uint32_t g_hp_gms_calls;
static volatile uint32_t g_hp_detail, g_hp_fail_lines;
static volatile uint32_t g_hp_hist[8];
static volatile uint32_t g_hp_gms_total, g_hp_gms_avail;
static volatile uint32_t g_hp_hw_logged;
static volatile uint32_t g_hp_va_calls, g_hp_va_fails, g_hp_va_bytes, g_hp_va_max;
static volatile uint32_t g_hp_va_detail, g_hp_va_fail_lines;
static volatile uint32_t g_hp_map_calls, g_hp_map_fails, g_hp_map_bytes,
    g_hp_map_max;
static uint32_t g_hp_last_report_ms;

static void hp_hist(uint32_t bytes) {
  unsigned b;
  if (bytes < 64u) b = 0;
  else if (bytes < 256u) b = 1;
  else if (bytes < 1024u) b = 2;
  else if (bytes < 4096u) b = 3;
  else if (bytes < 16384u) b = 4;
  else if (bytes < 65536u) b = 5;
  else if (bytes < 262144u) b = 6;
  else b = 7;
  __sync_fetch_and_add(&g_hp_hist[b], 1u);
}

static void hp_note_alloc(cpu_t *cpu, int32_t heap, uint32_t bytes,
                          uint32_t zero, uint32_t p) {
  unsigned n = __sync_add_and_fetch(&g_hp_alloc_calls, 1u);
  __sync_fetch_and_add(&g_hp_alloc_bytes, bytes);
  hp_hist(bytes);
  if (bytes > g_hp_alloc_max) {
    uint32_t old = g_hp_alloc_max;
    g_hp_alloc_max = bytes;
    if (bytes > old && __sync_add_and_fetch(&g_hp_hw_logged, 1u) <= 24u)
      win32_logf("heap: new size high-water 0x%x (%u B) tid=%u heap=%d",
                 bytes, bytes, (unsigned)cpu->tid, (int)heap);
  }
  {
    unsigned d = __sync_fetch_and_add(&g_hp_detail, 1u);
    if (d < 40u || (n & 0xFFFFu) == 0u)
      win32_logf("heap: alloc #%u tid=%u heap=%d size=0x%x (%u) zero=%u -> 0x%x",
                 n, (unsigned)cpu->tid, (int)heap, bytes, bytes, zero, p);
  }
  if (!p) {
    unsigned f;
    __sync_fetch_and_add(&g_hp_alloc_fails, 1u);
    f = __sync_fetch_and_add(&g_hp_fail_lines, 1u);
    if (f < 12u)
      win32_logf("heap: FAILED tid=%u heap=%d size=0x%x (%u)",
                 (unsigned)cpu->tid, (int)heap, bytes, bytes);
  }
}

/* Walk one arena's block list and total the used/free bytes.  Caller holds
 * g_heap_lock so the list cannot change underneath the walk. */
static void hp_heap_usage(cpu_t *c, int idx, uint32_t *used, uint32_t *freetotal,
                          uint32_t *nfree, uint32_t *maxfree) {
  win32_heap *h = &g_heaps[idx];
  uint32_t u = 0, f = 0, nf = 0, mx = 0, off = h->first, guard = 0;
  uint32_t prev_off = 0;
  while (off && guard++ < 2000000u) {
    /* A corrupted/foreign block chain used to dereference a wild offset and
     * crash the host inside this diagnostic (retail-menu run: host exception
     * at win32_heap_report).  Stop at the arena end and say where. */
    if (off < HBLK_HDR || off >= h->size || off + HBLK_HDR > h->size) {
      win32_logf("heap walk: heap[%d] bad next 0x%x (after block 0x%x, "
                 "base=0x%x size=0x%x) - walk stopped", idx, off, prev_off,
                 h->base, h->size);
      break;
    }
    hblk *b = blk_at(c, h, off);
    if (b->flags & HBLK_FREE) {
      f += b->size;
      nf++;
      if (b->size > mx) mx = b->size;
    } else {
      u += b->size;
    }
    prev_off = off;
    off = b->next;
  }
  *used = u;
  *freetotal = f;
  *nfree = nf;
  *maxfree = mx;
}

void win32_heap_report(const char *why) {
  cpu_t *c = win32_cpu;
  unsigned i;
  g_hp_last_report_ms = (uint32_t)os_tick_ms();
  win32_logf("heap: report(%s) alloc=%u fail=%u free=%u realloc=%u bytes=%u "
             "max=%u gms=%u",
             why ? why : "-", g_hp_alloc_calls, g_hp_alloc_fails,
             g_hp_free_calls, g_hp_realloc_calls, g_hp_alloc_bytes,
             g_hp_alloc_max, g_hp_gms_calls);
  for (i = 0; i < WIN32_MAX_HEAPS; i++) {
    uint32_t used = 0, fr = 0, nf = 0, mx = 0;
    if (!g_heaps[i].used) continue;
    os_lock_enter(&g_heap_lock, INFINITE);
    if (c) hp_heap_usage(c, (int)i, &used, &fr, &nf, &mx);
    os_lock_leave(&g_heap_lock);
    win32_logf("heap[%u] base=0x%x cap=0x%x brk=0x%x used=0x%x free=0x%x "
               "nfree=%u maxfree=0x%x",
               i, g_heaps[i].base, g_heaps[i].size, g_heaps[i].brk, used, fr,
               nf, mx);
  }
  win32_logf("heap: sizes <64=%u <256=%u <1K=%u <4K=%u <16K=%u <64K=%u "
             "<256K=%u >=256K=%u gms(total=0x%x avail=0x%x)",
             g_hp_hist[0], g_hp_hist[1], g_hp_hist[2], g_hp_hist[3],
             g_hp_hist[4], g_hp_hist[5], g_hp_hist[6], g_hp_hist[7],
             g_hp_gms_total, g_hp_gms_avail);
  {
    /* VirtualAlloc window [win32_va_lo, win32_va_hi) is the other memory wall:
     * the guest heap census above says nothing about reservations made here. */
    uint32_t total = 0, n = 0;
    os_lock_enter(&g_va_lock, INFINITE);
    for (int k = 0; k < g_va_n; k++) {
      if (g_va[k].state == MEM_FREE) continue;
      total += g_va[k].size;
      n++;
    }
    os_lock_leave(&g_va_lock);
    win32_logf("va: alloc=%u fail=%u bytes=%u max=0x%x live_regions=%u "
               "live_bytes=0x%x window=[0x%x,0x%x)",
               g_hp_va_calls, g_hp_va_fails, g_hp_va_bytes, g_hp_va_max, n,
               total, win32_va_lo, win32_va_hi);
    win32_logf("map: CreateFileMapping=%u fail=%u bytes=%u max=0x%x",
               g_hp_map_calls, g_hp_map_fails, g_hp_map_bytes, g_hp_map_max);
  }
}

/* ====================================================================== */
/* 10. Heap stubs                                                         */
/* ====================================================================== */
static uint32_t g_process_heap;

static int32_t heap_index_of(uint32_t h) {
  const win32_handle *e = win32_handle_getc(h, HT_HEAP);
  return e ? e->value : -1;
}

void win_kernel32_HeapCreate(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  uint32_t flags = WA(cpu, 0), initial = WA(cpu, 1), maxsz = WA(cpu, 2);
  (void)flags;
  uint32_t want = maxsz ? maxsz : (initial ? initial : 1u << 20);
  if (want < (1u << 20)) want = 1u << 20;
  if (want > (64u << 20)) want = 64u << 20;
  want = (want + 0xFFFu) & ~0xFFFu;
  uint32_t base = win32_va_alloc(cpu, 0, want, MEM_COMMIT, PAGE_READWRITE);
  if (!base) { WRET(cpu, 3, 0); return; }
  int idx = -1;
  for (int i = 0; i < WIN32_MAX_HEAPS; i++)
    if (!g_heaps[i].used) { idx = i; break; }
  if (idx < 0) { win32_va_free(cpu, base, want, MEM_RELEASE); WRET(cpu, 3, 0); return; }
  g_heaps[idx].base = base;
  g_heaps[idx].size = want;
  g_heaps[idx].first = 0;
  g_heaps[idx].brk = 0;
  g_heaps[idx].used = 1;
  g_heaps[idx].process_heap = 0;
  WRET(cpu, 3, win32_handle_alloc(HT_HEAP, idx, 0));
}

void win_kernel32_HeapDestroy(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  uint32_t h = WA(cpu, 0);
  int32_t idx = heap_index_of(h);
  if (idx < 0 || idx == 0) { WRET(cpu, 1, FALSE); return; }
  win32_va_free(cpu, g_heaps[idx].base, g_heaps[idx].size, MEM_RELEASE);
  g_heaps[idx].used = 0;
  win32_handle_free(h);
  WRET(cpu, 1, TRUE);
}

void win_kernel32_GetProcessHeap(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  if (!g_process_heap)
    g_process_heap = win32_handle_alloc(HT_HEAP, 0, 0);
  WRET(cpu, 0, g_process_heap);
}

/* capload-agent (task-8): owner stack when an API alloc/free touches the
 * watched block's neighbourhood (SREC_HEAP_WATCH). */
static void hw_note_api(struct cpu *cpu, const char *what, uint32_t p,
                        uint32_t size) {
  uint32_t wl;
  if (!win32_heap_watch_off || !p || !g_heaps[0].used) return;
  wl = g_heaps[0].base + win32_heap_watch_off;
  if (p + (size ? size : 1u) + 0x40u < wl || p > wl + 0x200u) return;
  srec_logf("heap-watch: %s ptr=%x size=%x watch_block=%x tid=%u "
            "stk=%x,%x,%x,%x,%x,%x,%x,%x\n", what, (unsigned)p,
            (unsigned)size, (unsigned)wl, (unsigned)srec_current_thread,
            (unsigned)g_ld32(cpu, cpu->esp + 0x10),
            (unsigned)g_ld32(cpu, cpu->esp + 0x14),
            (unsigned)g_ld32(cpu, cpu->esp + 0x18),
            (unsigned)g_ld32(cpu, cpu->esp + 0x1c),
            (unsigned)g_ld32(cpu, cpu->esp + 0x20),
            (unsigned)g_ld32(cpu, cpu->esp + 0x24),
            (unsigned)g_ld32(cpu, cpu->esp + 0x28),
            (unsigned)g_ld32(cpu, cpu->esp + 0x2c));
}

void win_kernel32_HeapAlloc(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  uint32_t h = WA(cpu, 0), flags = WA(cpu, 1), bytes = WA(cpu, 2);
  int32_t idx = heap_index_of(h);
  if (idx < 0) { WRET(cpu, 3, err(ERROR_INVALID_HANDLE)); return; }
  uint32_t p = win32_heap_alloc(cpu, idx, bytes, (flags & HEAP_ZERO_MEMORY) != 0);
  hp_note_alloc(cpu, idx, bytes, (flags & HEAP_ZERO_MEMORY) ? 1u : 0u, p);
  hw_note_api(cpu, "api-alloc", p, bytes);
  /* diagnostic: does an allocation land on the watched CCFile block? */
  { extern uint32_t srec_watch_ccfile;
    if (srec_watch_ccfile && p && p <= srec_watch_ccfile &&
        srec_watch_ccfile < p + (bytes ? bytes : 1u))
      srec_logf("hp-alloc-hits-ccfile: ptr=%x size=%x watch=%x tid=%u "
                "stk=%x,%x,%x,%x,%x,%x,%x,%x,%x,%x\n", (unsigned)p,
                (unsigned)bytes, (unsigned)srec_watch_ccfile,
                (unsigned)srec_current_thread,
                (unsigned)g_ld32(cpu, win_sp_ + 0x10),
                (unsigned)g_ld32(cpu, win_sp_ + 0x14),
                (unsigned)g_ld32(cpu, win_sp_ + 0x18),
                (unsigned)g_ld32(cpu, win_sp_ + 0x1c),
                (unsigned)g_ld32(cpu, win_sp_ + 0x20),
                (unsigned)g_ld32(cpu, win_sp_ + 0x24),
                (unsigned)g_ld32(cpu, win_sp_ + 0x28),
                (unsigned)g_ld32(cpu, win_sp_ + 0x2c),
                (unsigned)g_ld32(cpu, win_sp_ + 0x30),
                (unsigned)g_ld32(cpu, win_sp_ + 0x34));
  }
  if (!p) os_tlsdata()->last_error = ERROR_NOT_ENOUGH_MEMORY;
  WRET(cpu, 3, p);
}

void win_kernel32_HeapReAlloc(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  uint32_t h = WA(cpu, 0), flags = WA(cpu, 1), p = WA(cpu, 2), bytes = WA(cpu, 3);
  int32_t idx = heap_index_of(h);
  if (idx < 0) { WRET(cpu, 4, err(ERROR_INVALID_HANDLE)); return; }
  uint32_t np = win32_heap_realloc(cpu, idx, p, bytes);
  __sync_fetch_and_add(&g_hp_realloc_calls, 1u);
  if (np && (flags & HEAP_ZERO_MEMORY)) {
    uint32_t olds = 0;
    win32_heap_size(cpu, idx, np, &olds);
    if (bytes > olds && g_range(cpu, np + olds, bytes - olds))
      memset(cpu->mem + np + olds, 0, bytes - olds);
  }
  WRET(cpu, 4, np);
}

void win_kernel32_HeapFree(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  uint32_t h = WA(cpu, 0), flags = WA(cpu, 1), p = WA(cpu, 2);
  int32_t idx = heap_index_of(h);
  (void)flags;
  if (idx < 0) { WRET(cpu, 3, err(ERROR_INVALID_HANDLE)); return; }
  __sync_fetch_and_add(&g_hp_free_calls, 1u);
  { extern uint32_t srec_watch_ccfile;
    uint32_t sz = 0;
    win32_heap_size(cpu, idx, p, &sz);
    hw_note_api(cpu, "api-free", p, sz);
    if (srec_watch_ccfile && p && p <= srec_watch_ccfile &&
        srec_watch_ccfile < p + (sz ? sz : 1u))
      srec_logf("hp-free-hits-ccfile: ptr=%x size=%x watch=%x tid=%u "
                "stk=%x,%x,%x,%x,%x,%x,%x,%x,%x,%x\n", (unsigned)p,
                (unsigned)sz, (unsigned)srec_watch_ccfile,
                (unsigned)srec_current_thread,
                (unsigned)g_ld32(cpu, win_sp_ + 0x10),
                (unsigned)g_ld32(cpu, win_sp_ + 0x14),
                (unsigned)g_ld32(cpu, win_sp_ + 0x18),
                (unsigned)g_ld32(cpu, win_sp_ + 0x1c),
                (unsigned)g_ld32(cpu, win_sp_ + 0x20),
                (unsigned)g_ld32(cpu, win_sp_ + 0x24),
                (unsigned)g_ld32(cpu, win_sp_ + 0x28),
                (unsigned)g_ld32(cpu, win_sp_ + 0x2c),
                (unsigned)g_ld32(cpu, win_sp_ + 0x30),
                (unsigned)g_ld32(cpu, win_sp_ + 0x34));
    if (srec_watch_ccfile && p && p <= srec_watch_ccfile &&
        srec_watch_ccfile < p + (sz ? sz : 1u)) {
      extern void srec_ttr_dump(unsigned tid, const char *tag);
      srec_ttr_dump((unsigned)srec_current_thread, "free-hits-ccfile");
    }
  }
  WRET(cpu, 3, win32_heap_free(cpu, idx, p) ? TRUE : FALSE);
}

void win_kernel32_HeapSize(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  uint32_t h = WA(cpu, 0), flags = WA(cpu, 1), p = WA(cpu, 2);
  int32_t idx = heap_index_of(h);
  uint32_t size = 0;
  (void)flags;
  if (idx < 0) { WRET(cpu, 3, (uint32_t)-1); return; }
  if (!win32_heap_size(cpu, idx, p, &size)) { WRET(cpu, 3, (uint32_t)-1); return; }
  WRET(cpu, 3, size);
}

/* ====================================================================== */
/* 11. Virtual memory stubs                                               */
/* ====================================================================== */
void win_kernel32_VirtualAlloc(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  uint32_t addr = WA(cpu, 0), size = WA(cpu, 1), type = WA(cpu, 2),
           protect = WA(cpu, 3);
  if (!size) { WRET(cpu, 4, err(ERROR_INVALID_PARAMETER)); return; }
  uint32_t r = win32_va_alloc(cpu, addr, size, type, protect);
  {
    unsigned n = __sync_add_and_fetch(&g_hp_va_calls, 1u);
    __sync_fetch_and_add(&g_hp_va_bytes, size);
    if (size > g_hp_va_max) g_hp_va_max = size;
    {
      unsigned d = __sync_fetch_and_add(&g_hp_va_detail, 1u);
      if (d < 40u || (n & 0x3FFFu) == 0u)
        win32_logf("va: VirtualAlloc #%u tid=%u want=0x%x type=0x%x prot=0x%x "
                   "-> 0x%x",
                   n, (unsigned)cpu->tid, size, type, protect, r);
    }
    if (!r) {
      __sync_fetch_and_add(&g_hp_va_fails, 1u);
      if (__sync_fetch_and_add(&g_hp_va_fail_lines, 1u) < 12u)
        win32_logf("va: VirtualAlloc FAILED tid=%u want=0x%x type=0x%x",
                   (unsigned)cpu->tid, size, type);
    }
  }
  WRET(cpu, 4, r);
}

void win_kernel32_VirtualFree(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  uint32_t addr = WA(cpu, 0), size = WA(cpu, 1), type = WA(cpu, 2);
  if (!addr) { WRET(cpu, 3, err(ERROR_INVALID_PARAMETER)); return; }
  WRET(cpu, 3, win32_va_free(cpu, addr, size, type) ? TRUE : FALSE);
}

void win_kernel32_VirtualProtect(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  uint32_t addr = WA(cpu, 0), size = WA(cpu, 1), prot = WA(cpu, 2),
           oldp = WA(cpu, 3);
  win32_va region;
  (void)size;
  (void)prot;
  /* Protections are not enforced: the guest's flat memory array is always
   * readable and writable, exactly like the target hardware for this game. */
  if (!win32_va_query(cpu, addr, &region)) {
    if (oldp) g_st32(cpu, oldp, PAGE_READWRITE);
    WRET(cpu, 4, err(ERROR_INVALID_PARAMETER));
    return;
  }
  if (oldp) g_st32(cpu, oldp, region.protect ? region.protect : PAGE_READWRITE);
  WRET(cpu, 4, TRUE);
}

void win_kernel32_VirtualQuery(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  uint32_t addr = WA(cpu, 0), info = WA(cpu, 1), len = WA(cpu, 2);
  win32_va r;
  if (!info || len < sizeof(MEMORY_BASIC_INFORMATION)) {
    WRET(cpu, 3, err(ERROR_INVALID_PARAMETER));
    return;
  }
  if (!win32_va_query(cpu, addr, &r)) {
    /* not tracked: report the neighbour as committed private memory */
    r.base = addr & ~0xFFFu;
    r.size = 0x1000;
    r.state = MEM_COMMIT;
    r.protect = PAGE_READWRITE;
  }
  MEMORY_BASIC_INFORMATION m;
  memset(&m, 0, sizeof m);
  m.BaseAddress = (PVOID)(uintptr_t)r.base;
  m.AllocationBase = (PVOID)(uintptr_t)r.base;
  m.AllocationProtect = r.protect ? r.protect : PAGE_READWRITE;
  m.RegionSize = r.size;
  m.State = r.state;
  m.Protect = r.state == MEM_FREE ? PAGE_NOACCESS : (r.protect ? r.protect : PAGE_READWRITE);
  m.Type = r.state == MEM_FREE ? 0 : MEM_PRIVATE;
  if (g_range(cpu, info, (uint32_t)sizeof m))
    memcpy(cpu->mem + info, &m, sizeof m);
  WRET(cpu, 3, (uint32_t)sizeof m);
}

/* ====================================================================== */
/* 12. File stubs                                                         */
/* ====================================================================== */
/* Fill an OVERLAPPED the way Windows does for an operation that completed
 * synchronously: Internal = STATUS_SUCCESS, InternalHigh = bytes transferred, and
 * the caller's event (if any) signalled. */
static win32_event_t *event_of(uint32_t h);

/* Overlapped bookkeeping.  The engine hands the same OVERLAPPED-sized object to
 * ReadFile and then to GetOverlappedResult, but that object is its own stream
 * struct: the first two words are not reliable scratch (the engine rewrites them
 * between the two calls).  Reading Internal/InternalHigh back out of guest
 * memory therefore reports "still pending" for transfers that already finished.
 * Record what this shim completed for each OVERLAPPED pointer instead, and keep
 * writing Internal/InternalHigh for guests that do look at them. */
#define WIN32_MAX_OVL 64
static struct { uint32_t ov; uint32_t bytes; } g_ovl[WIN32_MAX_OVL];
static unsigned g_ovl_next;

static void ovl_record(uint32_t ov, uint32_t bytes) {
  if (!ov) return;
  for (int i = 0; i < WIN32_MAX_OVL; i++)
    if (g_ovl[i].ov == ov) { g_ovl[i].bytes = bytes; return; }
  g_ovl_next = (g_ovl_next + 1) % WIN32_MAX_OVL;
  g_ovl[g_ovl_next].ov = ov;
  g_ovl[g_ovl_next].bytes = bytes;
}

static int ovl_bytes(uint32_t ov, uint32_t *bytes) {
  for (int i = 0; i < WIN32_MAX_OVL; i++)
    if (ov && g_ovl[i].ov == ov) {
      if (bytes) *bytes = g_ovl[i].bytes;
      return 1;
    }
  return 0;
}

static void overlapped_complete(cpu_t *cpu, uint32_t ov, uint32_t bytes) {
  if (!ov || !g_range(cpu, ov, 0x1C)) return;
  g_st32(cpu, ov + 0, 0);
  g_st32(cpu, ov + 4, bytes);
  uint32_t ev = g_ld32(cpu, ov + 0x10);
  if (ev) {
    win32_event_t *e = event_of(ev);
    if (e) __atomic_store_n(&e->signalled, 1, __ATOMIC_RELEASE);
  }
  ovl_record(ov, bytes);
}

static win32_file_t *file_of(uint32_t h) {
  win32_handle *e = win32_handle_get(h, HT_FILE);
  if (!e || e->value < 0 || e->value >= WIN32_MAX_FILES) return 0;
  return g_files[e->value].used ? &g_files[e->value] : 0;
}

static win32_file_t *file_alloc_ex(const char *host_path, int overlapped) {
  for (int i = 0; i < WIN32_MAX_FILES; i++) {
    if (!g_files[i].used) {
      g_files[i].used = 1;
      g_files[i].console = 0;
      g_files[i].overlapped = overlapped;
      g_files[i].write_discard = 0;
      win32_strlcpy(g_files[i].path, host_path, WIN32_PATH);
      return &g_files[i];
    }
  }
  return 0;
}

static win32_file_t *file_alloc(const char *host_path) {
  return file_alloc_ex(host_path, 0);
}
static void file_release(win32_file_t *f) { f->used = 0; }

/* Shared implementation of CreateFileA / CreateFileW. */
static uint32_t create_file_common(cpu_t *cpu, const char *name, uint32_t access,
                                   uint32_t share, uint32_t disposition,
                                   uint32_t flags, uint32_t *err_out) {
  char host[WIN32_PATH] = {0};
  unsigned oflags = 0;
  os_stat_t st;
  int exist;
  int want_read = (access & (GENERIC_READ | 0x00000001u)) != 0;
  int want_write = (access & (GENERIC_WRITE | 0x00000002u)) != 0;
  int overlapped = (flags & FILE_FLAG_OVERLAPPED) != 0;   /* 0x40000000 */
#define CREATE_FILE_FAIL(why)                                              \
  win32_logf("CreateFile \"%s\" FAILED (%s): access=0x%x share=0x%x "      \
             "disp=%u flags=0x%x exist=%d host=\"%s\"",                    \
             name ? name : "(null)", (why), (unsigned)access,              \
             (unsigned)share, (unsigned)disposition, (unsigned)flags,      \
             exist, host)
  (void)share;
  if (!name || !name[0]) {
    exist = 0;
    CREATE_FILE_FAIL("empty name");
    *err_out = ERROR_PATH_NOT_FOUND;
    return INVALID_HANDLE_VALUE;
  }
  if (!want_read && !want_write) want_read = 1;
  if (!win32_map_path(cpu, name, host, sizeof host)) {
    exist = 0;
    CREATE_FILE_FAIL("path mapping");
    *err_out = ERROR_PATH_NOT_FOUND;
    return INVALID_HANDLE_VALUE;
  }
  exist = os_stat_path(host, &st) == 0;
  if (exist && st.attr_dir) {
    /* opening a directory as a file: give it a handle that only supports
     * attributes, like Windows would with FILE_FLAG_BACKUP_SEMANTICS */
    CREATE_FILE_FAIL("is a directory");
    *err_out = ERROR_ACCESS_DENIED;
    return INVALID_HANDLE_VALUE;
  }
  switch (disposition) {
    case CREATE_NEW:
      oflags = OS_CREATE | OS_EXCL | OS_WRITE | (want_read ? OS_READ : 0);
      break;
    case CREATE_ALWAYS:
      oflags = OS_CREATE | OS_TRUNC | OS_WRITE | (want_read ? OS_READ : 0);
      break;
    case OPEN_ALWAYS:
      oflags = OS_CREATE | OS_READ | OS_WRITE;
      break;
    case TRUNCATE_EXISTING:
      oflags = OS_TRUNC | (want_read ? OS_READ : 0) | OS_WRITE;
      break;
    case OPEN_EXISTING:
    default:
      oflags = (want_read ? OS_READ : 0) | (want_write ? OS_WRITE : 0);
      break;
  }
  if (oflags & OS_CREATE) ensure_parent_dir(host);
  if (oflags == (OS_READ | OS_WRITE) || oflags == OS_WRITE) {
    /* opening an existing file for update must not truncate */
  }
  win32_file_t *f = file_alloc_ex(host, overlapped);
  if (!f) {
    CREATE_FILE_FAIL("no free file slot");
    *err_out = ERROR_TOO_MANY_OPEN_FILES;
    return INVALID_HANDLE_VALUE;
  }
  if (os_open(host, oflags, &f->f) != 0) {
    /* The engine rewrites its config files (CREATE_ALWAYS + GENERIC_READ |
     * GENERIC_WRITE) while the read handle it opened earlier is still live.
     * Windows would grant that; some hosts do not (the directory/ACL setup on
     * this machine denies write access to the existing files even though it
     * allows creating new ones and reading them).  The guest only needs a
     * coherent writable file model, so fall back to the read-only host file and
     * let WriteFile/SetEndOfFile succeed without persisting anything - the guest
     * sees a writable file whose new content is simply dropped on close. */
    if (oflags & OS_WRITE) {
      if (os_open(host, OS_READ | (exist ? 0 : OS_CREATE), &f->f) == 0) {
        f->write_discard = 1;
        win32_logf("CreateFile \"%s\": host denies write access (err %d); "
                   "serving a writable file whose changes are not persisted",
                   host, os_last_native_error());
        goto opened;
      }
    }
    CREATE_FILE_FAIL("os_open");
    win32_logf("  os_open failed: host=\"%s\" oflags=0x%x (read=%d write=%d "
               "create=%d trunc=%d) native_err=%d",
               host, oflags, (oflags & OS_READ) ? 1 : 0,
               (oflags & OS_WRITE) ? 1 : 0, (oflags & OS_CREATE) ? 1 : 0,
               (oflags & OS_TRUNC) ? 1 : 0, os_last_native_error());
    file_release(f);
    *err_out = exist ? ERROR_ACCESS_DENIED : ERROR_FILE_NOT_FOUND;
    return INVALID_HANDLE_VALUE;
  }
opened:
  {
    int slot = (int)(f - g_files);
    uint32_t h = win32_handle_alloc(HT_FILE, slot, 0);
    if (!h) { os_close(&f->f); file_release(f); *err_out = ERROR_TOO_MANY_OPEN_FILES;
              return INVALID_HANDLE_VALUE; }
    *err_out = 0;
#if 1 /* TEMP: log every CreateFile */
    win32_logf("CreateFile \"%s\" access=0x%x share=0x%x disp=%u flags=0x%x "
               "overlapped=%d -> h=%08x",
               host, (unsigned)access, (unsigned)share, (unsigned)disposition,
               (unsigned)flags, overlapped, (unsigned)h);
#endif
    return h;
  }
}

void win_kernel32_CreateFileA(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  char name[WIN32_PATH];
  uint32_t e = 0;
  g_strcpy_out(cpu, WA(cpu, 0), name, sizeof name);
  uint32_t h = create_file_common(cpu, name, WA(cpu, 1), WA(cpu, 2), WA(cpu, 4),
                                  WA(cpu, 5), &e);
  if (h == INVALID_HANDLE_VALUE) os_tlsdata()->last_error = e;
  WRET(cpu, 7, h);
}

void win_kernel32_CreateFileW(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  char name[WIN32_PATH];
  WCHAR wname[WIN32_PATH];
  uint32_t e = 0;
  g_wstrcpy_out(cpu, WA(cpu, 0), wname, WIN32_PATH);
  for (unsigned i = 0; i < WIN32_PATH; i++) {
    name[i] = (char)(wname[i] & 0xFF);
    if (!wname[i]) break;
  }
  name[WIN32_PATH - 1] = 0;
  uint32_t h = create_file_common(cpu, name, WA(cpu, 1), WA(cpu, 2), WA(cpu, 4),
                                  WA(cpu, 5), &e);
  if (h == INVALID_HANDLE_VALUE) os_tlsdata()->last_error = e;
  WRET(cpu, 7, h);
}

/* The engine's async stream manager requires a full block per request; a partial
 * transfer at end-of-file is reported as "Read bytes diffrent from requested"
 * (sMFile_StreamMgr.inl:1384).  Windows also returns the short count, so pad the
 * tail with zeros (never touching data that exists) to satisfy the caller.
 * Set WIN32_READFILE_PAD_SHORT to 0 for exact Windows semantics. */
#define WIN32_READFILE_PAD_SHORT 0

/* Log throttles for ReadFile: streaming the 585 MB texture cache issues ~10 000
 * reads; logging each one floods logcat (which fills up and slows/stalls the run
 * being measured).  First reads of each *file* are kept (the slot is reused for
 * different files, so the current path's hash resets the counters), then every
 * 512th, plus the first few short reads because EOF behaviour matters. */
static unsigned g_rd_all[WIN32_MAX_FILES];
static unsigned g_rd_short[WIN32_MAX_FILES];
static unsigned g_rd_debug[WIN32_MAX_FILES];
static unsigned g_rd_hash[WIN32_MAX_FILES];

static unsigned rd_path_hash(const char *s) {
  unsigned h = 2166136261u;
  while (*s) { h ^= (unsigned char)*s++; h *= 16777619u; }
  return h;
}

void win_kernel32_ReadFile(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  uint32_t h = WA(cpu, 0), buf = WA(cpu, 1), n = WA(cpu, 2), got = WA(cpu, 3);
  uint32_t ov = WA(cpu, 4);
  uint32_t read = 0;
  if (h == (uint32_t)-1) {
    if (got) g_st32(cpu, got, 0);
    WRET(cpu, 5, err(ERROR_INVALID_HANDLE));
    return;
  }
  win32_file_t *f = file_of(h);
  if (!f) {
    if (got) g_st32(cpu, got, 0);
    WRET(cpu, 5, err(ERROR_INVALID_HANDLE));
    return;
  }
  if (!n) {
    if (got) g_st32(cpu, got, 0);
    WRET(cpu, 5, TRUE);
    return;
  }
  if (!g_range(cpu, buf, n)) {
    if (got) g_st32(cpu, got, 0);
    WRET(cpu, 5, err(ERROR_INVALID_PARAMETER));
    return;
  }
  /* A positioned read: the byte offset comes from the caller's OVERLAPPED,
   * whose layout is Internal(+0) InternalHigh(+4) Offset(+8) OffsetHigh(+0xC)
   * hEvent(+0x10).  Reading the offset from +0/+4 would pick up the NT status
   * and the transferred count instead of the file offset. */
  int64_t want_off = -1;
  uint32_t ov_pre[5] = {0, 0, 0, 0, 0};
  int ov_usable = (ov && g_range(cpu, ov, 0x14)) ? 1 : 0;
  if (ov_usable)
    for (int i = 0; i < 5; i++) ov_pre[i] = g_ld32(cpu, ov + 4 * i);
  if (ov_usable) {
    uint32_t lo = g_ld32(cpu, ov + 8), hi = g_ld32(cpu, ov + 0xC);
    int64_t off = (int64_t)(((uint64_t)hi << 32) | lo);
    int64_t sz = os_size(&f->f);
    if (off >= 0 && off <= sz) {
      want_off = off;
      os_seek(&f->f, want_off, 0 /* SEEK_SET */);
    }
  }
  {
    int64_t before = os_seek(&f->f, 0, 1 /* SEEK_CUR */);
    uint32_t total = 0;
    int rc = 0;
    int fi = (int)(f - g_files);
    while (total < n) {
      uint32_t chunk = 0;
      rc = os_read(&f->f, cpu->mem + buf + total, n - total, &chunk);
      if (rc != 0 || chunk == 0) break;    /* error or end of file */
      total += chunk;
    }
    read = total;
    {
      unsigned ph = (fi >= 0 && fi < WIN32_MAX_FILES) ? rd_path_hash(f->path) : 0u;
      if (fi >= 0 && fi < WIN32_MAX_FILES && ph != g_rd_hash[fi]) {
        g_rd_hash[fi] = ph;
        g_rd_all[fi] = 0;
        g_rd_short[fi] = 0;
        g_rd_debug[fi] = 0;
      }
      unsigned n_all = (fi >= 0 && fi < WIN32_MAX_FILES) ? ++g_rd_all[fi] : 0u;
      unsigned n_short = 0;
      if (read < n && fi >= 0 && fi < WIN32_MAX_FILES) n_short = ++g_rd_short[fi];
      if (n_all <= 12u || (n_all & 0x1FFu) == 0u ||
          (read < n && n_short <= 4u))
        win32_logf("ReadFile \"%s\" off=%ld want=%u got=%u%s th=%u ret=%x esp=%x",
                   f->path, (long)before, (unsigned)n, (unsigned)read,
                   (read < n) ? " (SHORT)" : "", (unsigned)cpu->tid,
                   (unsigned)g_ld32(cpu, win_sp_), (unsigned)win_sp_);
    }
#if 1 /* TEMP: log every CreateFile */
    {
      unsigned n_dbg = (fi >= 0 && fi < WIN32_MAX_FILES) ? ++g_rd_debug[fi] : 0u;
      if (n_dbg <= 4u || (n_dbg & 0xFFFu) == 0u) {
        win32_logf("  ReadFile h=%08x buf=%08x n=%u lpOverlapped=%08x fileov=%d "
                   "ov_pre=[%08x %08x %08x %08x %08x] seek_used=%d",
                   (unsigned)h, (unsigned)buf, (unsigned)n, (unsigned)ov,
                   f->overlapped, (unsigned)ov_pre[0], (unsigned)ov_pre[1],
                   (unsigned)ov_pre[2], (unsigned)ov_pre[3], (unsigned)ov_pre[4],
                   want_off >= 0 ? 1 : 0);
        if (ov_usable)
          win32_logf("  ReadFile ov_post=[%08x %08x %08x %08x %08x]",
                     (unsigned)g_ld32(cpu, ov + 0), (unsigned)g_ld32(cpu, ov + 4),
                     (unsigned)g_ld32(cpu, ov + 8), (unsigned)g_ld32(cpu, ov + 0xC),
                     (unsigned)g_ld32(cpu, ov + 0x10));
      }
    }
#endif
  }
#if WIN32_READFILE_PAD_SHORT
  if (read < n) {
    /* only at end-of-file: zero the rest of the requested block */
    int64_t pos = os_seek(&f->f, 0, 1 /* SEEK_CUR */);
    if (pos >= 0 && pos >= os_size(&f->f)) {
      for (uint32_t i = read; i < n; i++) cpu->mem[buf + i] = 0;
      win32_logf("ReadFile \"%s\": padded %u zero bytes at EOF (block request)",
                 f->path, (unsigned)(n - read));
      read = n;
    }
  }
#endif
#if WIN32_READFILE_PAD_SHORT
  if (read < n) {
    int64_t pos = os_seek(&f->f, 0, 1);
    if (pos >= 0 && pos >= os_size(&f->f)) {
      for (uint32_t i = read; i < n; i++) cpu->mem[buf + i] = 0;
      read = n;
    }
  }
#endif
  if (ov_usable) {
    /* The transfer is already done: publish it like a synchronously completed
     * overlapped operation.  Do this whenever the caller supplied an OVERLAPPED,
     * even if the handle was opened without FILE_FLAG_OVERLAPPED: the engine's
     * stream code always passes one and always waits on it afterwards. */
    overlapped_complete(cpu, ov, read);
  }
  if (got) g_st32(cpu, got, read);
  WRET(cpu, 5, TRUE);
}

void win_kernel32_WriteFile(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  uint32_t h = WA(cpu, 0), buf = WA(cpu, 1), n = WA(cpu, 2), wrote = WA(cpu, 3);
  uint32_t ov = WA(cpu, 4);
  uint32_t w = 0;
  const win32_handle *ce = win32_handle_getc(h, HT_CONSOLE);
  if (ce) {
    if (n && g_range(cpu, buf, n)) {
      if (ce->value == 2) os_write_stderr((const char *)cpu->mem + buf, n);
      else os_write_stdout((const char *)cpu->mem + buf, n);
    }
    if (wrote) g_st32(cpu, wrote, n);
    WRET(cpu, 5, TRUE);
    return;
  }
  win32_file_t *f = file_of(h);
  if (!f) { if (wrote) g_st32(cpu, wrote, 0); WRET(cpu, 5, err(ERROR_INVALID_HANDLE)); return; }
  if (!n) { if (wrote) g_st32(cpu, wrote, 0); WRET(cpu, 5, TRUE); return; }
  if (f->write_discard) {
    /* writable in the guest's eyes, not on the host (see create_file_common) */
    if (wrote) g_st32(cpu, wrote, n);
    if (ov && g_range(cpu, ov, 0x14)) overlapped_complete(cpu, ov, n);
    WRET(cpu, 5, TRUE);
    return;
  }
  if (!g_range(cpu, buf, n)) {
    if (wrote) g_st32(cpu, wrote, 0);
    WRET(cpu, 5, err(ERROR_INVALID_PARAMETER));
    return;
  }
  if (os_write(&f->f, cpu->mem + buf, n, &w) != 0) {
    if (wrote) g_st32(cpu, wrote, 0);
    WRET(cpu, 5, err(ERROR_OPERATION_ABORTED));
    return;
  }
  if (wrote) g_st32(cpu, wrote, w);
  if (ov && g_range(cpu, ov, 0x14)) overlapped_complete(cpu, ov, w);
  WRET(cpu, 5, TRUE);
}

void win_kernel32_SetFilePointer(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  uint32_t h = WA(cpu, 0), dist = WA(cpu, 1), hiaddr = WA(cpu, 2),
           method = WA(cpu, 3);
  win32_file_t *f = file_of(h);
  if (!f) { WRET(cpu, 4, INVALID_SET_FILE_POINTER); err(ERROR_INVALID_HANDLE); return; }
  int64_t off = (int64_t)(int32_t)dist;
  if (hiaddr) off |= ((int64_t)(int32_t)g_ld32(cpu, hiaddr)) << 32;
  int64_t r = os_seek(&f->f, off, (int)method);
  if (r < 0) { WRET(cpu, 4, INVALID_SET_FILE_POINTER); err(ERROR_INVALID_PARAMETER); return; }
  if (hiaddr) g_st32(cpu, hiaddr, (uint32_t)((uint64_t)r >> 32));
  WRET(cpu, 4, (uint32_t)(uint64_t)r);
}

void win_kernel32_SetEndOfFile(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  uint32_t h = WA(cpu, 0);
  win32_file_t *f = file_of(h);
  if (!f) { WRET(cpu, 1, err(ERROR_INVALID_HANDLE)); return; }
  if (f->write_discard) { WRET(cpu, 1, TRUE); return; }
  int64_t cur = os_seek(&f->f, 0, OS_SEEK_CUR);
  WRET(cpu, 1, os_truncate(&f->f, cur) == 0 ? TRUE : err(ERROR_ACCESS_DENIED));
}

void win_kernel32_GetFileSize(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  uint32_t h = WA(cpu, 0), hiaddr = WA(cpu, 1);
  win32_file_t *f = file_of(h);
  if (!f) { WRET(cpu, 2, INVALID_FILE_SIZE); err(ERROR_INVALID_HANDLE); return; }
  int64_t sz = os_size(&f->f);
  if (hiaddr) g_st32(cpu, hiaddr, (uint32_t)((uint64_t)sz >> 32));
  win32_logf("GetFileSize \"%s\" -> %ld", f->path, (long)sz);
  WRET(cpu, 2, (uint32_t)(uint64_t)sz);
}

void win_kernel32_GetFileType(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  uint32_t h = WA(cpu, 0);
  if (win32_handle_getc(h, HT_CONSOLE)) { WRET(cpu, 1, FILE_TYPE_CHAR); return; }
  WRET(cpu, 1, file_of(h) ? (uint32_t)FILE_TYPE_DISK : (uint32_t)FILE_TYPE_UNKNOWN);
}

void win_kernel32_FlushFileBuffers(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  uint32_t h = WA(cpu, 0);
  win32_file_t *f = file_of(h);
  if (!f) { WRET(cpu, 1, err(ERROR_INVALID_HANDLE)); return; }
  os_flush(&f->f);
  WRET(cpu, 1, TRUE);
}

void win_kernel32_CloseHandle(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  uint32_t h = WA(cpu, 0);
  win32_handle *e = win32_handle_get(h, HT_FILE);
  if (e) {
    if (e->value >= 0 && e->value < WIN32_MAX_FILES && g_files[e->value].used) {
      os_close(&g_files[e->value].f);
      file_release(&g_files[e->value]);
    }
    win32_handle_free(h);
    WRET(cpu, 1, TRUE);
    return;
  }
  if (win32_handle_get(h, HT_THREAD)) {
    win32_handle *t = win32_handle_get(h, HT_THREAD);
    os_thread_release(t->value);
    win32_handle_free(h);
    WRET(cpu, 1, TRUE);
    return;
  }
  if (win32_handle_get(h, HT_EVENT)) {
    win32_handle *t = win32_handle_get(h, HT_EVENT);
    if (t->value >= 0 && t->value < WIN32_MAX_EVENTS) g_events[t->value].used = 0;
    win32_handle_free(h);
    WRET(cpu, 1, TRUE);
    return;
  }
  if (win32_handle_get(h, HT_MUTEX)) {
    win32_handle *t = win32_handle_get(h, HT_MUTEX);
    if (t->value >= 0 && t->value < WIN32_MAX_MUTEXES) g_mutexes[t->value].used = 0;
    win32_handle_free(h);
    WRET(cpu, 1, TRUE);
    return;
  }
  if (win32_handle_get(h, HT_FIND)) {
    win32_handle *t = win32_handle_get(h, HT_FIND);
    if (t->value >= 0 && t->value < WIN32_MAX_FINDS && g_finds[t->value].used) {
      if (g_finds[t->value].dir) os_closedir(g_finds[t->value].dir);
      g_finds[t->value].used = 0;
    }
    win32_handle_free(h);
    WRET(cpu, 1, TRUE);
    return;
  }
  if (win32_handle_get(h, HT_CONSOLE)) { WRET(cpu, 1, TRUE); return; }
  if (win32_handle_get(h, HT_HEAP)) { WRET(cpu, 1, err(ERROR_INVALID_HANDLE)); return; }
  if (win32_handle_get(h, HT_KEY)) {
    win32_handle_free(h);
    WRET(cpu, 1, TRUE);
    return;
  }
  if (win32_handle_free(h)) { WRET(cpu, 1, TRUE); return; }
  WRET(cpu, 1, err(ERROR_INVALID_HANDLE));
}

void win_kernel32_DeleteFileA(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  char host[WIN32_PATH];
  if (!win32_map_path_g(cpu, WA(cpu, 0), host, sizeof host)) {
    WRET(cpu, 1, err(ERROR_INVALID_NAME));
    return;
  }
  WRET(cpu, 1, os_delete(host) == 0 ? TRUE : err(ERROR_FILE_NOT_FOUND));
}

void win_kernel32_GetFileAttributesA(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  char host[WIN32_PATH];
  os_stat_t st;
  if (!win32_map_path_g(cpu, WA(cpu, 0), host, sizeof host) ||
      os_stat_path(host, &st) != 0) {
#if 1 /* TEMP: log every CreateFile */
    win32_logf("GetFileAttributesA \"%s\" -> FAILED (host=\"%s\")",
               host[0] ? host : "?", host);
#endif
    WRET(cpu, 1, err(ERROR_FILE_NOT_FOUND) | INVALID_FILE_ATTRIBUTES);
    return;
  }
#if 1 /* TEMP: log every CreateFile */
  win32_logf("GetFileAttributesA \"%s\" -> %s", host,
             st.attr_dir ? "DIRECTORY" : "FILE");
#endif
  WRET(cpu, 1, st.attr_dir ? FILE_ATTRIBUTE_DIRECTORY : FILE_ATTRIBUTE_ARCHIVE);
}

void win_kernel32_GetFileTime(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  uint32_t h = WA(cpu, 0), c = WA(cpu, 1), a = WA(cpu, 2), w = WA(cpu, 3);
  win32_file_t *f = file_of(h);
  os_stat_t st;
  uint64_t ft = 0;
  if (!f) { WRET(cpu, 4, err(ERROR_INVALID_HANDLE)); return; }
  if (os_stat_path(f->path, &st) == 0) ft = st.mtime_100ns;
  if (!ft) ft = os_utc_filetime();
  if (c) { g_st32(cpu, c, (uint32_t)ft); g_st32(cpu, c + 4, (uint32_t)(ft >> 32)); }
  if (a) { g_st32(cpu, a, (uint32_t)ft); g_st32(cpu, a + 4, (uint32_t)(ft >> 32)); }
  if (w) { g_st32(cpu, w, (uint32_t)ft); g_st32(cpu, w + 4, (uint32_t)(ft >> 32)); }
  WRET(cpu, 4, TRUE);
}

void win_kernel32_SetFileTime(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  /* timestamps are not propagated to the host file system: the guest's
   * save-game logic only compares FileTime values it wrote itself */
  WRET(cpu, 4, file_of(WA(cpu, 0)) ? TRUE : err(ERROR_INVALID_HANDLE));
}

void win_kernel32_GetOverlappedResult(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  uint32_t ov = WA(cpu, 1), transferred = WA(cpu, 2);
  uint32_t wait = WA(cpu, 3);
  uint32_t bytes = 0;
  uint32_t status = 0;
  int ov_sane = (ov && g_range(cpu, ov, 0x1C)) ? 1 : 0;
  uint32_t done = 0;
  if (ovl_bytes(ov, &done)) {
    /* this shim already completed a transfer for this OVERLAPPED */
    if (ov_sane) {
      g_st32(cpu, ov + 0, 0);
      g_st32(cpu, ov + 4, done);
    }
    if (transferred) g_st32(cpu, transferred, done);
#if 1 /* TEMP: log every CreateFile */
    {
      static unsigned n_gor;
      if (++n_gor <= 8u || (n_gor & 0x3FFu) == 0u)
        win32_logf("GetOverlappedResult ov=%08x -> TRUE (%u bytes, shim record)",
                   (unsigned)ov, (unsigned)done);
    }
#endif
    WRET(cpu, 4, TRUE);
    return;
  }
  if (ov_sane) {
    status = g_ld32(cpu, ov + 0);
    bytes = g_ld32(cpu, ov + 4);
    if (status != 0 && status != 0x103u /* STATUS_PENDING */) {
      /* the operation failed: report the recorded status as the last error */
#if 1 /* TEMP: log every CreateFile */
      win32_logf("GetOverlappedResult ov=%08x status=%08x bytes=%u wait=%u "
                 "-> FALSE (op failed)", (unsigned)ov, (unsigned)status,
                 (unsigned)bytes, (unsigned)wait);
#endif
      if (transferred) g_st32(cpu, transferred, bytes);
      os_tlsdata()->last_error = ERROR_IO_DEVICE;
      WRET(cpu, 4, FALSE);
      return;
    }
    if (status == 0x103u && !wait) {
      if (transferred) g_st32(cpu, transferred, 0);
#if 1 /* TEMP: log every CreateFile */
      win32_logf("GetOverlappedResult ov=%08x status=%08x -> FALSE (pending)",
                 (unsigned)ov, (unsigned)status);
#endif
      os_tlsdata()->last_error = ERROR_IO_INCOMPLETE;
      WRET(cpu, 4, FALSE);       /* still pending, no wait requested */
      return;
    }
  }
#if 1 /* TEMP: log every CreateFile */
  win32_logf("GetOverlappedResult h=%08x ov=%08x ov_sane=%d status=%08x "
             "bytes=%u wait=%u -> TRUE",
             (unsigned)WA(cpu, 0), (unsigned)ov, ov_sane, (unsigned)status,
             (unsigned)bytes, (unsigned)wait);
#endif
  (void)wait;
  if (transferred) g_st32(cpu, transferred, bytes);
  WRET(cpu, 4, TRUE);
}

/* ---- wildcard matching for FindFirstFile ---- */
static int glob_match(const char *pat, const char *str) {
  /* Win32 FindFirstFile quirk: "*.*" matches every name, including names
   * without a dot (directories such as "surfaces" are listed by Windows for
   * "C:\Sbz1\*.*").  Without this the engine's CDirectoryNode listing skipped
   * every extensionless directory, so MXR CXR_SurfaceContext::AddSurfaces
   * never descended into surfaces\ and CompiledSurfaces.xsu was never loaded
   * (task-16: RGB $$$DEFAULT$$$ placeholders for missing surfaces). */
  if (pat[0] == '*' && pat[1] == '.' && pat[2] == '*' && pat[3] == 0)
    return 1;
  if (pat[0] == '*' && pat[1] == '.' && pat[2] == 0)
    return 1;
  while (*pat) {
    if (*pat == '*') {
      pat++;
      if (!*pat) return 1;
      for (const char *s = str; *s; s++)
        if (glob_match(pat, s)) return 1;
      return glob_match(pat, str + strlen(str));
    }
    if (!*str) return 0;
    if (*pat != '?' && lower_ch(*pat) != lower_ch(*str)) return 0;
    pat++;
    str++;
  }
  return *str == 0;
}

static void find_data_write(cpu_t *cpu, uint32_t addr, win32_find_t *fs) {
  WIN32_FIND_DATAA d;
  if (!addr || !g_range(cpu, addr, (uint32_t)sizeof d)) return;
  memset(&d, 0, sizeof d);
  d.dwFileAttributes = fs->attr;
  d.ftLastWriteTime.dwLowDateTime = (DWORD)fs->mtime;
  d.ftLastWriteTime.dwHighDateTime = (DWORD)(fs->mtime >> 32);
  d.ftCreationTime = d.ftLastWriteTime;
  d.ftLastAccessTime = d.ftLastWriteTime;
  d.nFileSizeLow = (DWORD)fs->size;
  d.nFileSizeHigh = (DWORD)(fs->size >> 32);
  win32_strlcpy((char *)d.cFileName, fs->name, MAX_PATH);
  memcpy(cpu->mem + addr, &d, sizeof d);
}

static int find_next_match(cpu_t *cpu, win32_find_t *fs, uint32_t addr) {
  char name[MAX_PATH];
  int is_dir = 0;
  while (os_readdir(fs->dir, name, sizeof name, &is_dir)) {
    if (!name[0]) continue;
    if (!glob_match(fs->mask, name)) continue;
    char full[WIN32_PATH];
    unsigned n = win32_strlcpy(full, fs->host_dir, sizeof full);
    if (n && full[n - 1] != '/' && full[n - 1] != '\\') {
      if (n + 2 >= sizeof full) continue;
      full[n++] = '/';
      full[n] = 0;
    }
    win32_strlcpy(full + n, name, sizeof full - n);
    os_stat_t st;
    if (os_stat_path(full, &st) != 0) { st.attr_dir = (uint32_t)is_dir; st.size = 0; st.mtime_100ns = 0; }
    win32_strlcpy(fs->name, name, sizeof fs->name);
    fs->attr = st.attr_dir ? FILE_ATTRIBUTE_DIRECTORY : FILE_ATTRIBUTE_ARCHIVE;
    fs->size = st.size;
    fs->mtime = st.mtime_100ns;
    find_data_write(cpu, addr, fs);
    return 1;
  }
  return 0;
}

void win_kernel32_FindFirstFileA(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  char pattern[WIN32_PATH], dpart[WIN32_PATH], host[WIN32_PATH];
  uint32_t data = WA(cpu, 1);
  g_strcpy_out(cpu, WA(cpu, 0), pattern, sizeof pattern);
  if (!pattern[0]) { WRET(cpu, 2, err(ERROR_PATH_NOT_FOUND) | INVALID_HANDLE_VALUE); return; }
  for (unsigned i = 0; pattern[i]; i++) if (pattern[i] == '\\') pattern[i] = '/';
  char *slash = 0;
  for (char *p = pattern; *p; p++) if (*p == '/') slash = p;
  const char *mask;
  if (slash) {
    unsigned n = (unsigned)(slash - pattern);
    memcpy(dpart, pattern, n);
    dpart[n] = 0;
    mask = slash + 1;
  } else {
    dpart[0] = 0;
    mask = pattern;
  }
  if (!win32_map_path(cpu, dpart, host, sizeof host)) {
    WRET(cpu, 2, err(ERROR_PATH_NOT_FOUND) | INVALID_HANDLE_VALUE);
    return;
  }
  int slot = -1;
  for (int i = 0; i < WIN32_MAX_FINDS; i++)
    if (!g_finds[i].used) { slot = i; break; }
  if (slot < 0) { WRET(cpu, 2, err(ERROR_TOO_MANY_OPEN_FILES) | INVALID_HANDLE_VALUE); return; }
  win32_find_t *fs = &g_finds[slot];
  memset(fs, 0, sizeof *fs);
  fs->dir = os_opendir(host);
  { /* which directories the engine scans: the GUI/menu .xrg files live in
     * Sbz1/Gui and are only read if that directory is enumerated */
    static unsigned n;
    if (n < 40u) {
      n++;
      win32_logf("FindFirstFile \"%s\" (host \"%s\") -> %s", pattern, host,
                 fs->dir ? "ok" : "MISSING");
    }
  }
  if (!fs->dir) { WRET(cpu, 2, err(ERROR_PATH_NOT_FOUND) | INVALID_HANDLE_VALUE); return; }
  fs->used = 1;
  win32_strlcpy(fs->host_dir, host, sizeof fs->host_dir);
  win32_strlcpy(fs->mask, mask, sizeof fs->mask);
  if (!find_next_match(cpu, fs, data)) {
    os_closedir(fs->dir);
    fs->dir = 0;
    fs->used = 0;
    WRET(cpu, 2, err(ERROR_NO_MORE_FILES) | INVALID_HANDLE_VALUE);
    return;
  }
  WRET(cpu, 2, win32_handle_alloc(HT_FIND, slot, 0));
}

void win_kernel32_FindNextFileA(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  uint32_t h = WA(cpu, 0), data = WA(cpu, 1);
  const win32_handle *e = win32_handle_getc(h, HT_FIND);
  if (!e || e->value < 0 || e->value >= WIN32_MAX_FINDS ||
      !g_finds[e->value].used) {
    WRET(cpu, 2, err(ERROR_INVALID_HANDLE));
    return;
  }
  WRET(cpu, 2, find_next_match(cpu, &g_finds[e->value], data) ? TRUE
                                                             : err(ERROR_NO_MORE_FILES));
}

void win_kernel32_FindClose(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  uint32_t h = WA(cpu, 0);
  const win32_handle *e = win32_handle_getc(h, HT_FIND);
  if (e && e->value >= 0 && e->value < WIN32_MAX_FINDS) {
    if (g_finds[e->value].dir) os_closedir(g_finds[e->value].dir);
    g_finds[e->value].used = 0;
  }
  win32_handle_free(h);
  WRET(cpu, 1, TRUE);
}

void win_kernel32_CreateDirectoryA(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  char host[WIN32_PATH];
  os_stat_t st;
  if (!win32_map_path_g(cpu, WA(cpu, 0), host, sizeof host)) {
    WRET(cpu, 2, err(ERROR_INVALID_NAME));
    return;
  }
  if (os_stat_path(host, &st) == 0) {
    WRET(cpu, 2, err(st.attr_dir ? ERROR_ALREADY_EXISTS : ERROR_ACCESS_DENIED));
    return;
  }
  /* recursive: the original installer created the tree, the port must too */
  WRET(cpu, 2, os_mkdir_p(host) == 0 ? TRUE : err(ERROR_ACCESS_DENIED));
}

void win_kernel32_RemoveDirectoryA(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  char host[WIN32_PATH];
  if (!win32_map_path_g(cpu, WA(cpu, 0), host, sizeof host)) {
    WRET(cpu, 1, err(ERROR_INVALID_NAME));
    return;
  }
  WRET(cpu, 1, os_rmdir(host) == 0 ? TRUE : err(ERROR_ACCESS_DENIED));
}

void win_kernel32_MoveFileA(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  char from[WIN32_PATH], to[WIN32_PATH];
  if (!win32_map_path_g(cpu, WA(cpu, 0), from, sizeof from) ||
      !win32_map_path_g(cpu, WA(cpu, 1), to, sizeof to)) {
    WRET(cpu, 2, err(ERROR_INVALID_NAME));
    return;
  }
  ensure_parent_dir(to);
  WRET(cpu, 2, os_rename(from, to) == 0 ? TRUE : err(ERROR_ACCESS_DENIED));
}

void win_kernel32_SetCurrentDirectoryA(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  char path[WIN32_PATH], host[WIN32_PATH];
  os_stat_t st;
  g_strcpy_out(cpu, WA(cpu, 0), path, sizeof path);
  if (!win32_map_path(cpu, path, host, sizeof host) ||
      os_stat_path(host, &st) != 0 || !st.attr_dir) {
    WRET(cpu, 1, err(ERROR_PATH_NOT_FOUND));
    return;
  }
  win32_set_cwd(path);
  WRET(cpu, 1, TRUE);
}

void win_kernel32_GetCurrentDirectoryA(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  uint32_t n = WA(cpu, 0), buf = WA(cpu, 1);
  char out[WIN32_PATH];
  unsigned len = win32_format(out, sizeof out, "C:\\%s", win32_get_cwd());
  for (unsigned i = 0; i < len; i++) if (out[i] == '/') out[i] = '\\';
  if (n == 0 || !buf) { WRET(cpu, 2, len + 1); return; }
  if (len + 1 > n) { WRET(cpu, 2, err(ERROR_INSUFFICIENT_BUFFER) | (len + 1)); return; }
  for (unsigned i = 0; i <= len; i++)
    if (g_range(cpu, buf + i, 1)) cpu->mem[buf + i] = (uint8_t)out[i];
  WRET(cpu, 2, len);
}

void win_kernel32_GetFullPathNameA(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  char path[WIN32_PATH], host[WIN32_PATH], norm[WIN32_PATH];
  uint32_t n = WA(cpu, 1), buf = WA(cpu, 2), filepart = WA(cpu, 3);
  g_strcpy_out(cpu, WA(cpu, 0), path, sizeof path);
  if (!path[0]) { WRET(cpu, 4, err(ERROR_INVALID_PARAMETER)); return; }
  /* full path = C:\ + <cwd> + path, normalised, backslashes */
  char tmp[WIN32_PATH], rel[WIN32_PATH];
  for (unsigned i = 0; path[i]; i++) if (path[i] == '\\') path[i] = '/';
  if (path[0] == '/') {
    win32_strlcpy(tmp, path + 1, sizeof tmp);
  } else {
    unsigned k = win32_format(tmp, sizeof tmp, "%s/%s", win32_get_cwd(), path);
    (void)k;
  }
  int abs = 0;
  norm_path(tmp, &abs, norm, sizeof norm);
  unsigned len = win32_format(rel, sizeof rel, "C:\\%s", norm);
  if (!rel[0]) rel[0] = 0;
  for (unsigned i = 0; i < len; i++) if (rel[i] == '/') rel[i] = '\\';
  for (unsigned i = 0; i < len; i++) if (rel[i] == '/') rel[i] = '\\';
  /* file part offset */
  if (filepart) {
    unsigned off = len;
    while (off > 0 && rel[off - 1] != '\\') off--;
    g_st32(cpu, filepart, (uint32_t)(buf + off));
  }
  (void)host;
  if (n == 0 || !buf) { WRET(cpu, 4, len + 1); return; }
  if (len + 1 > n) { WRET(cpu, 4, err(ERROR_INSUFFICIENT_BUFFER) | (len + 1)); return; }
  for (unsigned i = 0; i <= len; i++)
    if (g_range(cpu, buf + i, 1)) cpu->mem[buf + i] = (uint8_t)rel[i];
  WRET(cpu, 4, len);
}

void win_kernel32_GetModuleFileNameA(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  uint32_t hmod = WA(cpu, 0), buf = WA(cpu, 1), n = WA(cpu, 2);
  (void)hmod;
  const char *name = "C:\\Enclave.exe";
  unsigned len = (unsigned)strlen(name);
  if (n == 0 || !buf) { WRET(cpu, 3, len + 1); return; }
  unsigned copy = len < n - 1 ? len : n - 1;
  for (unsigned i = 0; i < copy; i++)
    if (g_range(cpu, buf + i, 1)) cpu->mem[buf + i] = (uint8_t)name[i];
  if (g_range(cpu, buf + copy, 1)) cpu->mem[buf + copy] = 0;
  WRET(cpu, 3, copy);
}

void win_kernel32_GetModuleHandleA(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  char name[WIN32_PATH];
  uint32_t a = WA(cpu, 0);
  if (!a) { WRET(cpu, 1, 0x00400000u); return; }   /* Enclave.exe image base */
  g_strcpy_out(cpu, a, name, sizeof name);
  /* the recompiled modules live in the same address space already */
  WRET(cpu, 1, 0x00400000u);
}

void win_kernel32_GetWindowsDirectoryA(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  uint32_t n = WA(cpu, 0), buf = WA(cpu, 1);
  const char *s = "C:\\WINDOWS";
  unsigned len = (unsigned)strlen(s);
  if (!buf || n < len + 1) { WRET(cpu, 2, len + 1); return; }
  for (unsigned i = 0; i <= len; i++)
    if (g_range(cpu, buf + i, 1)) cpu->mem[buf + i] = (uint8_t)s[i];
  WRET(cpu, 2, len);
}

void win_kernel32_GetSystemDirectoryA(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  uint32_t n = WA(cpu, 0), buf = WA(cpu, 1);
  const char *s = "C:\\WINDOWS\\SYSTEM32";
  unsigned len = (unsigned)strlen(s);
  if (!buf || n < len + 1) { WRET(cpu, 2, len + 1); return; }
  for (unsigned i = 0; i <= len; i++)
    if (g_range(cpu, buf + i, 1)) cpu->mem[buf + i] = (uint8_t)s[i];
  WRET(cpu, 2, len);
}

void win_kernel32_GetDriveTypeA(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  (void)WA(cpu, 0);
  WRET(cpu, 1, DRIVE_FIXED);
}

void win_kernel32_GetDiskFreeSpaceA(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  uint32_t spc = WA(cpu, 1), bps = WA(cpu, 2), freec = WA(cpu, 3),
           totalc = WA(cpu, 4);
  if (spc) g_st32(cpu, spc, 8);
  if (bps) g_st32(cpu, bps, 512);
  if (freec) g_st32(cpu, freec, 0x00100000u);
  if (totalc) g_st32(cpu, totalc, 0x00400000u);
  WRET(cpu, 5, TRUE);
}

/* ---- file mappings ---------------------------------------------------- */
void win_kernel32_CreateFileMappingA(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  uint32_t hfile = WA(cpu, 0), protect = WA(cpu, 2), hi = WA(cpu, 3),
           lo = WA(cpu, 4);
  int slot = -1;
  (void)protect;
  for (int i = 0; i < WIN32_MAX_MAPS; i++)
    if (!g_maps[i].used) { slot = i; break; }
  if (slot < 0) { WRET(cpu, 6, err(ERROR_NOT_ENOUGH_MEMORY)); return; }
  uint64_t size = ((uint64_t)hi << 32) | lo;
  win32_file_t *f = file_of(hfile);
  if (!size) {
    if (f) size = (uint64_t)os_size(&f->f);
    else size = 1u << 20;
  }
  if (!size) size = 0x1000;
  {
    unsigned n = __sync_add_and_fetch(&g_hp_map_calls, 1u);
    __sync_fetch_and_add(&g_hp_map_bytes, (uint32_t)size);
    if (size > g_hp_map_max) g_hp_map_max = (uint32_t)size;
    if (n <= 400u || (size > (256u << 20)))
      win32_logf("map: CreateFileMapping #%u tid=%u size=0x%x path=%s", n,
                 (unsigned)cpu->tid, (uint32_t)size, f ? f->path : "-");
    if (size > (256u << 20))
      win32_logf("map: REJECTED size=0x%x > 256 MiB port cap (tid=%u)",
                 (uint32_t)size, (unsigned)cpu->tid);
  }
  if (size > 256u << 20) { WRET(cpu, 6, err(ERROR_NOT_ENOUGH_MEMORY)); return; }
  uint32_t base = win32_va_alloc(cpu, 0, (uint32_t)size, MEM_COMMIT, PAGE_READWRITE);
  if (!base) {
    __sync_fetch_and_add(&g_hp_map_fails, 1u);
    win32_logf("map: REJECTED no VA for 0x%x", (uint32_t)size);
    WRET(cpu, 6, err(ERROR_NOT_ENOUGH_MEMORY)); return;
  }
  if (f) {
    uint32_t got = 0;
    os_seek(&f->f, 0, OS_SEEK_SET);
    os_read(&f->f, cpu->mem + base, (uint32_t)size, &got);
    win32_strlcpy(g_maps[slot].path, f->path, WIN32_PATH);
    g_maps[slot].rw = 1;
  } else {
    g_maps[slot].path[0] = 0;
    g_maps[slot].rw = 0;
  }
  g_maps[slot].used = 1;
  g_maps[slot].base = base;
  g_maps[slot].size = (uint32_t)size;
  WRET(cpu, 6, win32_handle_alloc(HT_MAPPING, slot, 0));
}

void win_kernel32_MapViewOfFile(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  uint32_t h = WA(cpu, 0), hi = WA(cpu, 2), lo = WA(cpu, 3), want = WA(cpu, 4);
  const win32_handle *e = win32_handle_getc(h, HT_MAPPING);
  if (!e || e->value < 0 || e->value >= WIN32_MAX_MAPS || !g_maps[e->value].used) {
    WRET(cpu, 5, err(ERROR_INVALID_HANDLE));
    return;
  }
  win32_map_t *m = &g_maps[e->value];
  uint64_t off = ((uint64_t)hi << 32) | lo;
  if (off >= m->size) { WRET(cpu, 5, err(ERROR_INVALID_PARAMETER)); return; }
  uint32_t avail = m->size - (uint32_t)off;
  uint32_t len = want ? (want < avail ? want : avail) : avail;
  m->base = m->base + (uint32_t)off;
  m->size = len;
  WRET(cpu, 5, m->base);
}

void win_kernel32_UnmapViewOfFile(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  uint32_t addr = WA(cpu, 0);
  for (int i = 0; i < WIN32_MAX_MAPS; i++) {
    if (!g_maps[i].used) continue;
    if (addr < g_maps[i].base || addr >= g_maps[i].base + g_maps[i].size) continue;
    if (g_maps[i].rw && g_maps[i].path[0]) {
      os_file out;
      if (os_open(g_maps[i].path, OS_WRITE | OS_CREATE | OS_TRUNC, &out) == 0) {
        os_write(&out, cpu->mem + g_maps[i].base, g_maps[i].size, 0);
        os_close(&out);
      }
    }
    win32_va_free(cpu, g_maps[i].base, g_maps[i].size, MEM_RELEASE);
    g_maps[i].used = 0;
    WRET(cpu, 1, TRUE);
    return;
  }
  WRET(cpu, 1, err(ERROR_INVALID_PARAMETER));
}

/* ====================================================================== */
/* 13. Process and thread stubs                                           */
/* ====================================================================== */
#define WIN32_MAX_THREADS 48
typedef struct {
  int used;
  int os_slot;
  uint32_t start;
  uint32_t param;
  volatile uint32_t exit_code;
  volatile int suspended;
  volatile int finished;
} win32_thread_info;

static win32_thread_info g_threads[WIN32_MAX_THREADS];
static uint32_t g_current_process_h;
static uint32_t g_process_id = 0x4C4Eu;   /* "LN" -- any stable value */
#define CURRENT_THREAD_PSEUDO 0xFFFFFFFEu

static void thread_body(void *arg) {
  int idx = (int)(intptr_t)arg;
  os_thread_data *td = os_tlsdata();
  td->thread_slot = idx;
  while (g_threads[idx].suspended) os_sleep_ms(1);
  if (g_thread_body)
    g_thread_body(win32_cpu, g_threads[idx].start, g_threads[idx].param);
  else
    win32_logf("win32: CreateThread(%08x) without win32_set_thread_body hook",
               (unsigned)g_threads[idx].start);
  g_threads[idx].exit_code = 0;
  g_threads[idx].finished = 1;
  td->thread_slot = -1;
}

void win_kernel32_GetCurrentProcess(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  if (!g_current_process_h)
    g_current_process_h = win32_handle_alloc(HT_PROCESS, 0, 0);
  WRET(cpu, 0, g_current_process_h);
}

void win_kernel32_GetCurrentProcessId(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  WRET(cpu, 0, g_process_id);
}

void win_kernel32_GetCurrentThread(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  WRET(cpu, 0, CURRENT_THREAD_PSEUDO);
}

void win_kernel32_GetCurrentThreadId(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  WRET(cpu, 0, os_thread_self_id());
}

void win_kernel32_OpenProcess(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  uint32_t pid = WA(cpu, 2);
  if (pid != g_process_id && pid != 0) { WRET(cpu, 3, err(ERROR_ACCESS_DENIED)); return; }
  WRET(cpu, 3, win32_handle_alloc(HT_PROCESS, 0, 0));
}

void win_kernel32_GetTickCount(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  WRET(cpu, 0, (uint32_t)os_tick_ms());
}

void win_kernel32_Sleep(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  uint32_t ms = WA(cpu, 0);
  { /* diagnostic: slow one guest thread's sleeps (timing-race A/B) */
    extern int srec_slow_tid;
    extern int srec_slow_scale;
    if (srec_slow_scale > 0 && srec_slow_tid >= 0 && ms > 0 &&
        (int)srec_current_thread == srec_slow_tid) {
      ms = ms * (uint32_t)srec_slow_scale;
      if (ms > 2000u) ms = 2000u;
    }
  }
  {
    static unsigned n;
    if ((n++ % 4000u) == 0u)
      win32_logf("Sleep(%u) thread=%u ret=%x", (unsigned)ms, srec_current_thread,
                 (unsigned)g_ld32(cpu, win_sp_));
  }
  /* also let real time pass (capped): the engine's thread handshakes were measured to
   * behave differently when nothing ever waits for real */
  srec_vclock_skip((uint64_t)ms * 1000u);
  /* livelock test: with an instant Sleep the pool waiters re-take the queue lock constantly and
   * starve the thread that must enqueue work; let real time pass (bounded) instead. */
  if (win32_sleep_real) {
    /* Windows always yields the CPU on Sleep(0) and blocks for the requested
     * time on Sleep(ms).  Skipping the wait outright turns a guest poll loop
     * (`while (!done) { pump(); Sleep(50); }`) into a spin: the audio/timer
     * worker threads measured ~200 000 iterations/s instead of 20, which burns
     * whole cores and starves the loader.  Mode 1 yields a short bounded slice
     * so virtual-time pacing is unchanged; mode 2 blocks for the full request. */
    unsigned host_ms;
    if (win32_sleep_real >= 2)
      host_ms = ms;
    else
      host_ms = ms ? (ms < 2u ? ms : 2u) : 1u;
    os_sleep_ms(host_ms);
  }

  WEND(cpu, 1);
}

void win_kernel32_CreateThread(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  uint32_t flags = WA(cpu, 4), tidptr = WA(cpu, 5), start = WA(cpu, 2),
           param = WA(cpu, 3);
  int idx = -1;
  for (int i = 0; i < WIN32_MAX_THREADS; i++)
    if (!g_threads[i].used) { idx = i; break; }
  if (idx < 0) { WRET(cpu, 6, err(ERROR_NOT_ENOUGH_MEMORY)); return; }
  g_threads[idx].used = 1;
  g_threads[idx].start = start;
  g_threads[idx].param = param;
  g_threads[idx].exit_code = STILL_ACTIVE;
  g_threads[idx].finished = 0;
  g_threads[idx].suspended = (flags & CREATE_SUSPENDED) ? 1 : 0;
  win32_logf("CreateThread flags=%x start=%x param=%x suspended=%d",
             (unsigned)flags, (unsigned)start, (unsigned)param,
             (int)g_threads[idx].suspended);
  g_threads[idx].os_slot = os_thread_start(thread_body, (void *)(intptr_t)idx, 0);
  if (g_threads[idx].os_slot < 0) {
    g_threads[idx].used = 0;
    WRET(cpu, 6, err(ERROR_NOT_ENOUGH_MEMORY));
    return;
  }
  if (tidptr) g_st32(cpu, tidptr, (uint32_t)(0x1000 + idx));
  WRET(cpu, 6, win32_handle_alloc(HT_THREAD, idx, 0));
}

void win_kernel32_ExitThread(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  uint32_t code = WA(cpu, 0);
  os_thread_data *td = os_tlsdata();
  WEND(cpu, 1);
  if (td->thread_slot >= 0) {
    g_threads[td->thread_slot].exit_code = code;
    g_threads[td->thread_slot].finished = 1;
    os_thread_leave();      /* does not return */
  }
  /* main thread: stop the guest, the port decides what happens next */
  win32_logf("win32: ExitThread(%u) on the main thread", (unsigned)code);
  cpu->halt = 1;
}

void win_kernel32_TerminateThread(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  const win32_handle *e = win32_handle_getc(WA(cpu, 0), HT_THREAD);
  uint32_t code = WA(cpu, 1);
  if (!e) { WRET(cpu, 2, err(ERROR_INVALID_HANDLE)); return; }
  g_threads[e->value].exit_code = code;
  g_threads[e->value].finished = 1;
  win32_logf("win32: TerminateThread(%d) is advisory only", (int)e->value);
  WRET(cpu, 2, TRUE);
}

void win_kernel32_ResumeThread(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  win32_logf("ResumeThread(h=%08x)", (unsigned)WA(cpu, 0));
  const win32_handle *e = win32_handle_getc(WA(cpu, 0), HT_THREAD);
  int prev;
  if (!e) { WRET(cpu, 1, err(ERROR_INVALID_HANDLE) | (uint32_t)-1); return; }
  prev = g_threads[e->value].suspended;
  g_threads[e->value].suspended = 0;
  WRET(cpu, 1, (uint32_t)prev);
}

void win_kernel32_GetExitCodeThread(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  const win32_handle *e = win32_handle_getc(WA(cpu, 0), HT_THREAD);
  uint32_t out = WA(cpu, 1);
  if (!e) { WRET(cpu, 2, err(ERROR_INVALID_HANDLE)); return; }
  if (out) g_st32(cpu, out, g_threads[e->value].finished
                              ? g_threads[e->value].exit_code : STILL_ACTIVE);
  WRET(cpu, 2, TRUE);
}

void win_kernel32_SetThreadPriority(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  uint32_t h = WA(cpu, 0), prio = WA(cpu, 1);
  if (h == CURRENT_THREAD_PSEUDO) { WRET(cpu, 2, TRUE); return; }
  const win32_handle *e = win32_handle_getc(h, HT_THREAD);
  if (!e) { WRET(cpu, 2, err(ERROR_INVALID_HANDLE)); return; }
  os_thread_set_prio(g_threads[e->value].os_slot, (int)prio);
  WRET(cpu, 2, TRUE);
}

void win_kernel32_GetThreadTimes(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  uint32_t h = WA(cpu, 0), creation = WA(cpu, 1), exit_t = WA(cpu, 2),
           kernel = WA(cpu, 3), user = WA(cpu, 4);
  uint32_t ft[2];
  uint64_t now = os_utc_filetime();
  (void)h;
  ft[0] = (uint32_t)now;
  ft[1] = (uint32_t)(now >> 32);
  if (creation) { g_st32(cpu, creation, ft[0]); g_st32(cpu, creation + 4, ft[1]); }
  if (exit_t) { g_st32(cpu, exit_t, 0); g_st32(cpu, exit_t + 4, 0); }
  if (kernel) { g_st32(cpu, kernel, 0); g_st32(cpu, kernel + 4, 0); }
  if (user) { g_st32(cpu, user, 0); g_st32(cpu, user + 4, 0); }
  WRET(cpu, 5, TRUE);
}

void win_kernel32_TerminateProcess(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  uint32_t h = WA(cpu, 0), code = WA(cpu, 1);
  win32_handle *e = win32_handle_get(h, HT_PROCESS);
  if (!e) { WRET(cpu, 2, err(ERROR_INVALID_HANDLE)); return; }
  if (e->value == 0) {
    win32_logf("win32: TerminateProcess(self, %u)", (unsigned)code);
    win32_shutdown();
    os_exit((int)code);
  }
  WRET(cpu, 2, TRUE);
}

/* Set by ExitProcess so the platform layer can decide whether to terminate the
 * process (Windows harness) or return to Java (Android, where killing the process
 * would hide the diagnostic scene). */
int win32_exit_requested;
int win32_exit_code;

void win_kernel32_ExitProcess(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  uint32_t code = WA(cpu, 0);
  win32_logf("win32: ExitProcess(%u) -- halting the guest", (unsigned)code);
  win32_exit_requested = 1;
  win32_exit_code = (int)code;
  WEND(cpu, 1);
  cpu->halt = 1;
}

/* ====================================================================== */
/* 14. Synchronisation stubs                                              */
/* ====================================================================== */
static win32_event_t *event_of(uint32_t h) {
  const win32_handle *e = win32_handle_getc(h, HT_EVENT);
  if (!e || e->value < 0 || e->value >= WIN32_MAX_EVENTS) return 0;
  return g_events[e->value].used ? &g_events[e->value] : 0;
}
static win32_mutex_t *mutex_of(uint32_t h) {
  const win32_handle *e = win32_handle_getc(h, HT_MUTEX);
  if (!e || e->value < 0 || e->value >= WIN32_MAX_MUTEXES) return 0;
  return g_mutexes[e->value].used ? &g_mutexes[e->value] : 0;
}
static win32_cs_t *cs_of(uint32_t addr) {
  for (int i = 0; i < WIN32_MAX_CS; i++)
    if (g_cs[i].used && g_cs[i].guest_addr == addr) return &g_cs[i];
  return 0;
}

void win_kernel32_InitializeCriticalSection(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  uint32_t addr = WA(cpu, 0);
  if (!addr) { WEND(cpu, 1); return; }
  if (!cs_of(addr)) {
    for (int i = 0; i < WIN32_MAX_CS; i++) {
      if (g_cs[i].used) continue;
      g_cs[i].used = 1;
      g_cs[i].guest_addr = addr;
      os_lock_init(&g_cs[i].lock);
      break;
    }
  }
  /* mirror a plausible RTL_CRITICAL_SECTION so guest code that inspects it
   * (some CRT/STL builds do) sees something sane */
  if (g_range(cpu, addr, 24)) {
    uint32_t zeros[6];
    memset(zeros, 0, sizeof zeros);
    zeros[1] = 0xFFFFFFFFu;   /* LockCount */
    zeros[2] = 0xFFFFFFFFu;   /* RecursionCount */
    zeros[5] = 0;             /* SpinCount */
    memcpy(cpu->mem + addr, zeros, sizeof zeros);
  }
  WEND(cpu, 1);
}

void win_kernel32_EnterCriticalSection(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  win32_cs_t *cs = cs_of(WA(cpu, 0));
  uint32_t h = WA(cpu, 0);
  uint64_t t0 = os_tick_ms();
  if (cs) os_lock_enter(&cs->lock, INFINITE);
  if (cs && os_tick_ms() - t0 > 200u) {
    /* cs wait: the section that kept this thread waiting, and who held it */
    win32_logf("cs wait: h=%x owner=%d depth=%d waiting-thread=%u took=%ums",
               (unsigned)h, (int)cs->lock.owner, (int)cs->lock.depth,
               srec_current_thread, (unsigned)(os_tick_ms() - t0));
  }
  WEND(cpu, 1);
}

void win_kernel32_LeaveCriticalSection(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  win32_cs_t *cs = cs_of(WA(cpu, 0));
  if (cs) os_lock_leave(&cs->lock);
  WEND(cpu, 1);
}

void win_kernel32_DeleteCriticalSection(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  win32_cs_t *cs = cs_of(WA(cpu, 0));
  if (cs) { os_lock_destroy(&cs->lock); cs->used = 0; cs->guest_addr = 0; }
  WEND(cpu, 1);
}

void win_kernel32_CreateEventA(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  uint32_t manual = WA(cpu, 1), initial = WA(cpu, 2);
  int slot = -1;
  for (int i = 0; i < WIN32_MAX_EVENTS; i++)
    if (!g_events[i].used) { slot = i; break; }
  if (slot < 0) { WRET(cpu, 4, err(ERROR_NOT_ENOUGH_MEMORY)); return; }
  g_events[slot].used = 1;
  g_events[slot].manual = manual ? 1 : 0;
  g_events[slot].signalled = initial ? 1 : 0;
  WRET(cpu, 4, win32_handle_alloc(HT_EVENT, slot, 0));
}

void win_kernel32_SetEvent(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  win32_event_t *ev = event_of(WA(cpu, 0));
  if (!ev) { WRET(cpu, 1, err(ERROR_INVALID_HANDLE)); return; }
  __atomic_store_n(&ev->signalled, 1, __ATOMIC_RELEASE);
  WRET(cpu, 1, TRUE);
}

void win_kernel32_ResetEvent(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  win32_event_t *ev = event_of(WA(cpu, 0));
  if (!ev) { WRET(cpu, 1, err(ERROR_INVALID_HANDLE)); return; }
  __atomic_store_n(&ev->signalled, 0, __ATOMIC_RELEASE);
  WRET(cpu, 1, TRUE);
}

void win_kernel32_PulseEvent(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  win32_event_t *ev = event_of(WA(cpu, 0));
  if (!ev) { WRET(cpu, 1, err(ERROR_INVALID_HANDLE)); return; }
  __atomic_store_n(&ev->signalled, 1, __ATOMIC_RELEASE);
  os_sleep_ms(0);
  __atomic_store_n(&ev->signalled, 0, __ATOMIC_RELEASE);
  WRET(cpu, 1, TRUE);
}

void win_kernel32_CreateMutexA(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  uint32_t initial = WA(cpu, 1);
  int slot = -1;
  for (int i = 0; i < WIN32_MAX_MUTEXES; i++)
    if (!g_mutexes[i].used) { slot = i; break; }
  if (slot < 0) { WRET(cpu, 3, err(ERROR_NOT_ENOUGH_MEMORY)); return; }
  g_mutexes[slot].used = 1;
  g_mutexes[slot].owned = 0;
  os_lock_init(&g_mutexes[slot].lock);
  if (initial) { os_lock_enter(&g_mutexes[slot].lock, INFINITE); g_mutexes[slot].owned = 1; }
  WRET(cpu, 3, win32_handle_alloc(HT_MUTEX, slot, 0));
}

void win_kernel32_OpenMutexA(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  /* named objects are not shared between processes here: an OpenMutex on a
   * name the port itself created returns that object, otherwise it fails */
  uint32_t h = win32_handle_find(HT_MUTEX, 0);
  if (!h) { WRET(cpu, 3, err(ERROR_FILE_NOT_FOUND)); return; }
  WRET(cpu, 3, h);
}

void win_kernel32_ReleaseMutex(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  win32_mutex_t *m = mutex_of(WA(cpu, 0));
  if (!m) { WRET(cpu, 1, err(ERROR_INVALID_HANDLE)); return; }
  if (!m->owned) { WRET(cpu, 1, err(ERROR_INVALID_PARAMETER)); return; }
  os_lock_leave(&m->lock);
  m->owned = 0;
  WRET(cpu, 1, TRUE);
}

/* ---- waits ---- */

/* Wait loops honour the virtual clock: a guest that polls a waitable object between units
 * of work is not slowed to the host's 1 ms sleep granularity. */
extern int srec_vclock;
void srec_vclock_skip(uint64_t us);

static void wait_relax(unsigned *spins) {
  (void)spins;
  /* measured: the virtual-clock variant spins the pumping threads flat (3 cores, no progress);
   * one real millisecond per poll lets the engine advance */
  os_sleep_ms(1);
}

static uint32_t wait_one(cpu_t *cpu, uint32_t h, uint32_t ms) {
  if (h == CURRENT_THREAD_PSEUDO) return WAIT_OBJECT_0;
  if (win32_handle_getc(h, HT_CONSOLE)) return WAIT_OBJECT_0;
  if (win32_handle_getc(h, HT_FILE)) return WAIT_OBJECT_0;
  if (win32_handle_getc(h, HT_PROCESS)) return WAIT_OBJECT_0;
  {
    win32_event_t *ev = event_of(h);
    if (ev) {
      uint64_t start = os_tick_ms();
      for (;;) {
        if (__atomic_load_n(&ev->signalled, __ATOMIC_ACQUIRE)) {
          if (!ev->manual) __atomic_store_n(&ev->signalled, 0, __ATOMIC_RELEASE);
          return WAIT_OBJECT_0;
        }
        if (ms != INFINITE && os_tick_ms() - start >= ms) return WAIT_TIMEOUT;
        if (ms == INFINITE && os_tick_ms() - start > 2000u) {
          /* a waiter that has been parked this long on one object is the deadlock candidate */
          static void *reported[8];
          static unsigned nrep;
          unsigned k, seen = 0;
          for (k = 0; k < nrep && k < 8u; k++)
            if (reported[k] == (void *)ev) { seen = 1; break; }
          if (!seen) {
            if (nrep < 8u) reported[nrep++] = (void *)ev;
            win32_logf("wait: event %x never signalled (thread %u, %.1fs)",
                       (unsigned)(uintptr_t)ev, (unsigned)os_thread_self_id(),
                       (double)(os_tick_ms() - start) / 1000.0);
          }
        }
        {
          /* name the object a hung run is blocked on (throttled) */
          static unsigned blocked;
          if (ms == INFINITE && (blocked++ % 4000u) == 0u)
            win32_logf("wait_one: blocking on EVENT h=%08x signalled=%d manual=%d",
                       (unsigned)h, (int)ev->signalled, (int)ev->manual);
        }
        { static unsigned spins; wait_relax(&spins); }
      }
    }
  }
  {
    win32_mutex_t *m = mutex_of(h);
    if (m) {
      if (m->owned && m->lock.owner == (int32_t)os_thread_self_id()) {
        m->lock.depth++;
        return WAIT_OBJECT_0;
      }
      if (ms == INFINITE) {
        /* Windows blocks here until the mutex is free.  The shim used to turn an
         * infinite wait into a 0-timeout try and return WAIT_TIMEOUT on the first
         * contended call, which the guest can read as a failure.  Block properly,
         * but cap it so a lost owner cannot hang the port for ever (5 s warning,
         * 30 s give-up - both logged once). */
        static unsigned mblocked;
        uint64_t t0 = os_tick_ms();
        if ((mblocked++ % 2000u) == 0u)
          win32_logf("wait_one: blocking on MUTEX h=%08x state=%d owner=%d "
                     "depth=%d self=%u owned=%d", (unsigned)h, (int)m->lock.state,
                     (int)m->lock.owner, (int)m->lock.depth,
                     (unsigned)os_thread_self_id(), (int)m->owned);
        for (;;) {
          if (os_lock_enter(&m->lock, 0) == 0) {
            m->owned = 1;
            return WAIT_OBJECT_0;
          }
          if (os_tick_ms() - t0 > 5000u) {
            static int warned;
            if (!warned) {
              warned = 1;
              win32_logf("wait_one: MUTEX h=%08x held for >5 s by thread %d "
                         "(self %u) - possible lost owner", (unsigned)h,
                         (int)m->lock.owner, (unsigned)os_thread_self_id());
            }
          }
          if (os_tick_ms() - t0 > 30000u) {
            win32_logf("wait_one: giving up on MUTEX h=%08x after 30 s",
                       (unsigned)h);
            return WAIT_TIMEOUT;
          }
          { static unsigned spins; wait_relax(&spins); }
        }
      }
      if (os_lock_enter(&m->lock, ms == 0xFFFFFFFFu ? 0u : ms) == 0) {
        m->owned = 1; return WAIT_OBJECT_0;
      }
      { static unsigned spins; wait_relax(&spins); }
      return WAIT_TIMEOUT;
    }
  }
  {
    const win32_handle *e = win32_handle_getc(h, HT_THREAD);
    if (e && e->value >= 0 && e->value < WIN32_MAX_THREADS) {
      if (g_threads[e->value].finished) return WAIT_OBJECT_0;
      if (os_thread_wait(g_threads[e->value].os_slot, ms) == 0) {
        g_threads[e->value].finished = 1;
        return WAIT_OBJECT_0;
      }
      return WAIT_TIMEOUT;
    }
  }
  (void)cpu;
  return WAIT_FAILED;
}

void win_kernel32_WaitForSingleObject(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  uint32_t h = WA(cpu, 0), ms = WA(cpu, 1);
  uint32_t r;
  if (ms == 0xFFFFFFFFu || ms >= 500u)
    win32_logf("WaitForSingleObject(h=%08x ms=%u)", (unsigned)h, (unsigned)ms);
  r = wait_one(cpu, h, ms);
  if (r == WAIT_FAILED) { os_tlsdata()->last_error = ERROR_INVALID_HANDLE; }
  {
    /* census (loading-stall probe): which thread parks on which object, with what
     * timeout and result.  Thread 1 was sampled inside this shim for 12/12 five-
     * second samples, so its timeout/handle is the thing to name. */
    static volatile unsigned calls[8];
    unsigned t = cpu->tid & 7u;
    unsigned n = __sync_add_and_fetch(&calls[t], 1u);
    if (n <= 8u || (n & 0xFFFu) == 0u)
      win32_logf("wait: tid=%u h=%08x type=%u ms=%u -> 0x%x", (unsigned)cpu->tid,
                 (unsigned)h, (unsigned)WIN32_HANDLE_TYPE(h), (unsigned)ms,
                 (unsigned)r);
  }
  WRET(cpu, 2, r);
}

void win_kernel32_WaitForMultipleObjects(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  uint32_t count = WA(cpu, 0), arr = WA(cpu, 1), wait_all = WA(cpu, 2),
           ms = WA(cpu, 3);
  uint64_t start = os_tick_ms();
  if (count == 0 || count > MAXIMUM_WAIT_OBJECTS) {
    WRET(cpu, 4, err(ERROR_INVALID_PARAMETER) | WAIT_FAILED);
    return;
  }
  for (;;) {
    int done = 0;
    for (uint32_t i = 0; i < count; i++) {
      uint32_t h = g_ld32(cpu, arr + i * 4);
      uint32_t r = wait_one(cpu, h, 0);
      if (r == WAIT_OBJECT_0) {
        if (!wait_all) { WRET(cpu, 4, WAIT_OBJECT_0 + i); return; }
        done++;
      }
    }
    if (wait_all && done == (int)count) { WRET(cpu, 4, WAIT_OBJECT_0); return; }
    if (ms != INFINITE && os_tick_ms() - start >= ms) {
      WRET(cpu, 4, WAIT_TIMEOUT);
      return;
    }
    os_sleep_ms(1);
  }
}

/* ====================================================================== */
/* 15. Interlocked, TLS, error state                                      */
/* ====================================================================== */
void win_kernel32_InterlockedIncrement(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  uint32_t addr = WA(cpu, 0);
  if (g_range(cpu, addr, 4)) {
    int32_t *p = (int32_t *)(void *)(cpu->mem + addr);
    WRET(cpu, 1, (uint32_t)__atomic_add_fetch(p, 1, __ATOMIC_SEQ_CST));
    return;
  }
  WRET(cpu, 1, 0);
}

void win_kernel32_InterlockedDecrement(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  uint32_t addr = WA(cpu, 0);
  if (g_range(cpu, addr, 4)) {
    int32_t *p = (int32_t *)(void *)(cpu->mem + addr);
    WRET(cpu, 1, (uint32_t)__atomic_sub_fetch(p, 1, __ATOMIC_SEQ_CST));
    return;
  }
  WRET(cpu, 1, 0);
}

void win_kernel32_TlsAlloc(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  /* one process-wide bump allocator; the value itself is stored per thread by
   * win_kernel32_TlsSetValue */
  static volatile int next_slot = 0;
  int slot = __atomic_fetch_add(&next_slot, 1, __ATOMIC_SEQ_CST);
  if (slot >= 63) { WRET(cpu, 0, 0xFFFFFFFFu); return; }
  WRET(cpu, 0, (uint32_t)slot);
}

void win_kernel32_TlsFree(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  uint32_t slot = WA(cpu, 0);
  if (slot >= 64) { WRET(cpu, 1, FALSE); return; }
  os_tlsdata()->tls[slot] = 0;
  WRET(cpu, 1, TRUE);
}

void win_kernel32_TlsSetValue(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  uint32_t slot = WA(cpu, 0), v = WA(cpu, 1);
  if (slot >= 64) { WRET(cpu, 2, FALSE); return; }
  os_tlsdata()->tls[slot] = (void *)(uintptr_t)v;
  WRET(cpu, 2, TRUE);
}

void win_kernel32_TlsGetValue(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  uint32_t slot = WA(cpu, 0);
  if (slot >= 64) { WRET(cpu, 1, 0); return; }
  WRET(cpu, 1, (uint32_t)(uintptr_t)os_tlsdata()->tls[slot]);
}

void win_kernel32_GetLastError(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  WRET(cpu, 0, os_tlsdata()->last_error);
}

void win_kernel32_SetLastError(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  os_tlsdata()->last_error = WA(cpu, 0);
  WEND(cpu, 1);
}

/* ====================================================================== */
/* 16. Version, timing, system information                                */
/* ====================================================================== */
/* Reported as Windows XP (5.1 build 2600): every 2002 Starbreeze component
 * gates its "modern OS" paths on >= 5.0. */
#define WIN32_VERSION_MAJOR 5
#define WIN32_VERSION_MINOR 1
#define WIN32_VERSION_BUILD 2600

void win_kernel32_GetVersion(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  uint32_t lo = (WIN32_VERSION_MINOR << 8) | WIN32_VERSION_MAJOR;
  WRET(cpu, 0, (WIN32_VERSION_BUILD << 16) | lo);
}

void win_kernel32_GetVersionExA(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  uint32_t p = WA(cpu, 0);
  OSVERSIONINFOA vi;
  if (!p || !g_range(cpu, p, (uint32_t)sizeof vi)) { WRET(cpu, 1, FALSE); return; }
  memcpy(&vi, cpu->mem + p, sizeof vi);
  if (vi.dwOSVersionInfoSize < sizeof vi) {
    /* caller passed an older/smaller struct: only fill its header */
    vi.dwMajorVersion = WIN32_VERSION_MAJOR;
    vi.dwMinorVersion = WIN32_VERSION_MINOR;
    vi.dwBuildNumber = WIN32_VERSION_BUILD;
    vi.dwPlatformId = VER_PLATFORM_WIN32_NT;
    if (g_range(cpu, p, vi.dwOSVersionInfoSize))
      memcpy(cpu->mem + p, &vi, vi.dwOSVersionInfoSize);
    WRET(cpu, 1, TRUE);
    return;
  }
  vi.dwOSVersionInfoSize = (DWORD)sizeof vi;
  vi.dwMajorVersion = WIN32_VERSION_MAJOR;
  vi.dwMinorVersion = WIN32_VERSION_MINOR;
  vi.dwBuildNumber = WIN32_VERSION_BUILD;
  vi.dwPlatformId = VER_PLATFORM_WIN32_NT;
  win32_strlcpy((char *)vi.szCSDVersion, "Service Pack 3", sizeof vi.szCSDVersion);
  memcpy(cpu->mem + p, &vi, sizeof vi);
  WRET(cpu, 1, TRUE);
}

void win_kernel32_QueryPerformanceCounter(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  uint32_t p = WA(cpu, 0);
  uint64_t v = os_perf_counter();
  if (p) { g_st32(cpu, p, (uint32_t)v); g_st32(cpu, p + 4, (uint32_t)(v >> 32)); }
  WRET(cpu, 1, TRUE);
}

void win_kernel32_QueryPerformanceFrequency(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  uint32_t p = WA(cpu, 0);
  uint64_t v = os_perf_freq();
  if (p) { g_st32(cpu, p, (uint32_t)v); g_st32(cpu, p + 4, (uint32_t)(v >> 32)); }
  WRET(cpu, 1, TRUE);
}

void win_kernel32_GetSystemInfo(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  uint32_t p = WA(cpu, 0);
  SYSTEM_INFO si;
  if (!p || !g_range(cpu, p, (uint32_t)sizeof si)) { WEND(cpu, 1); return; }
  memset(&si, 0, sizeof si);
  si.u.s.wProcessorArchitecture = PROCESSOR_ARCHITECTURE_INTEL;
  si.dwPageSize = 0x1000;
  si.lpMinimumApplicationAddress = (LPVOID)(uintptr_t)0x10000;
  si.lpMaximumApplicationAddress = (LPVOID)(uintptr_t)0x7FFEFFFF;
  si.dwActiveProcessorMask = 1;
  si.dwNumberOfProcessors = 1;
  si.dwProcessorType = PROCESSOR_INTEL_PENTIUM;
  si.dwAllocationGranularity = 0x10000;
  si.wProcessorLevel = 6;
  si.wProcessorRevision = 0x0601;
  memcpy(cpu->mem + p, &si, sizeof si);
  WEND(cpu, 1);
}

void win_kernel32_GetSystemMetrics(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  WRET(cpu, 1, (uint32_t)win32_screen_metric((int)WA(cpu, 0)));
}

void win_kernel32_GlobalMemoryStatus(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  uint32_t p = WA(cpu, 0);
  MEMORYSTATUS ms;
  if (!p || !g_range(cpu, p, (uint32_t)sizeof ms)) { WEND(cpu, 1); return; }
  memset(&ms, 0, sizeof ms);
  ms.dwLength = (DWORD)sizeof ms;
  ms.dwMemoryLoad = 50;
  ms.dwTotalPhys = (SIZE_T)(win32_mem_size ? win32_mem_size : (256u << 20));
  ms.dwAvailPhys = ms.dwTotalPhys / 2;
  ms.dwTotalPageFile = ms.dwTotalPhys;
  ms.dwAvailPageFile = ms.dwAvailPhys;
  ms.dwTotalVirtual = (SIZE_T)0x7FFEFFFFu;
  ms.dwAvailVirtual = ms.dwTotalVirtual - (win32_va_hi - win32_va_lo);
  {
    /* census: MCCDyn calls this wrapper on every allocation, so the count is
     * part of the allocation rate, and the numbers are what its sizing code
     * divides up.  The guest heap is 256 MiB; total phys here is 2 GiB. */
    unsigned n = __sync_add_and_fetch(&g_hp_gms_calls, 1u);
    g_hp_gms_total = (uint32_t)ms.dwTotalPhys;
    g_hp_gms_avail = (uint32_t)ms.dwAvailPhys;
    if (n <= 6u || (n & 0xFFFFu) == 0u)
      win32_logf("gms: #%u tid=%u total=0x%x avail=0x%x load=%u",
                 n, (unsigned)cpu->tid, (uint32_t)ms.dwTotalPhys,
                 (uint32_t)ms.dwAvailPhys, (unsigned)ms.dwMemoryLoad);
  }
  memcpy(cpu->mem + p, &ms, sizeof ms);
  WEND(cpu, 1);
}

void win_kernel32_IsProcessorFeaturePresent(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  uint32_t f = WA(cpu, 0);
  /* PF_FLOATING_POINT_PRECISION_ERRATA=0, PF_FLOATING_POINT_EMULATED=1,
   * PF_COMPARE_EXCHANGE_DOUBLE=2, PF_MMX_INSTRUCTIONS_AVAILABLE=3,
   * PF_XMMI_INSTRUCTIONS_AVAILABLE=6, PF_3DNOW_INSTRUCTIONS_AVAILABLE=7 */
  switch (f) {
    case 1: WRET(cpu, 1, FALSE); return;   /* FPU is present, not emulated */
    case 2: case 3: case 4: case 5: case 6: case 8:
      WRET(cpu, 1, TRUE); return;
    default: WRET(cpu, 1, FALSE); return;
  }
}

/* ---- time ---- */
static void filetime_to_systemtime(uint64_t ft, SYSTEMTIME *st) {
  /* FILETIME: 100ns ticks since 1601-01-01 */
  uint64_t secs = ft / 10000000ULL;
  uint64_t rem = ft % 10000000ULL;
  uint32_t days = (uint32_t)(secs / 86400ULL);
  uint32_t sod = (uint32_t)(secs % 86400ULL);
  uint32_t ms = (uint32_t)(rem / 10000ULL);
  st->wMilliseconds = (WORD)ms;
  st->wHour = (WORD)(sod / 3600u);
  st->wMinute = (WORD)((sod / 60u) % 60u);
  st->wSecond = (WORD)(sod % 60u);
  /* days since 1601-01-01 -> civil date (Howard Hinnant's algorithm) */
  int64_t z = (int64_t)days + 584754;   /* 1601-01-01 -> 1970-01-01 offset */
  z += 719468;
  int64_t era = (z >= 0 ? z : z - 146096) / 146097;
  uint32_t doe = (uint32_t)(z - era * 146097);
  uint32_t yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
  int64_t y = (int64_t)yoe + era * 400;
  uint32_t doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
  uint32_t mp = (5 * doy + 2) / 153;
  uint32_t d = doy - (153 * mp + 2) / 5 + 1;
  uint32_t m = mp + (mp < 10 ? 3 : -9);
  if (m <= 2) y++;
  st->wYear = (WORD)y;
  st->wMonth = (WORD)m;
  st->wDay = (WORD)d;
  st->wDayOfWeek = (WORD)((days + 1) % 7);
}

void win_kernel32_GetSystemTime(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  uint32_t p = WA(cpu, 0);
  SYSTEMTIME st;
  if (!p) { WEND(cpu, 1); return; }
  memset(&st, 0, sizeof st);
  filetime_to_systemtime(os_utc_filetime(), &st);
  if (g_range(cpu, p, (uint32_t)sizeof st)) memcpy(cpu->mem + p, &st, sizeof st);
  WEND(cpu, 1);
}

void win_kernel32_GetLocalTime(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  uint32_t p = WA(cpu, 0);
  SYSTEMTIME st;
  if (!p) { WEND(cpu, 1); return; }
  memset(&st, 0, sizeof st);
  filetime_to_systemtime(os_utc_filetime(), &st);
  if (g_range(cpu, p, (uint32_t)sizeof st)) memcpy(cpu->mem + p, &st, sizeof st);
  WEND(cpu, 1);
}

void win_kernel32_GetSystemTimeAsFileTime(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  uint32_t p = WA(cpu, 0);
  uint64_t v = os_utc_filetime();
  if (p) { g_st32(cpu, p, (uint32_t)v); g_st32(cpu, p + 4, (uint32_t)(v >> 32)); }
  WEND(cpu, 1);
}

void win_kernel32_FileTimeToSystemTime(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  uint32_t in = WA(cpu, 0), out = WA(cpu, 1);
  SYSTEMTIME st;
  if (!in || !out) { WRET(cpu, 2, FALSE); return; }
  memset(&st, 0, sizeof st);
  filetime_to_systemtime(((uint64_t)g_ld32(cpu, in + 4) << 32) | g_ld32(cpu, in), &st);
  if (g_range(cpu, out, (uint32_t)sizeof st)) memcpy(cpu->mem + out, &st, sizeof st);
  WRET(cpu, 2, TRUE);
}

void win_kernel32_FileTimeToLocalFileTime(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  uint32_t in = WA(cpu, 0), out = WA(cpu, 1);
  if (in && out && g_range(cpu, in, 8) && g_range(cpu, out, 8))
    memcpy(cpu->mem + out, cpu->mem + in, 8);
  WRET(cpu, 2, TRUE);
}

void win_kernel32_GetTimeZoneInformation(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  uint32_t p = WA(cpu, 0);
  TIME_ZONE_INFORMATION tz;
  memset(&tz, 0, sizeof tz);
  tz.Bias = 0;
  win32_strlcpy((char *)tz.StandardName, "", 32);
  if (p && g_range(cpu, p, (uint32_t)sizeof tz)) memcpy(cpu->mem + p, &tz, sizeof tz);
  WRET(cpu, 1, 0);   /* TIME_ZONE_ID_UNKNOWN */
}

/* ====================================================================== */
/* 17. Code pages, locale and string conversion                           */
/* ====================================================================== */
#define CP_ACTIVE 1252

void win_kernel32_GetACP(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  WRET(cpu, 0, CP_ACTIVE);
}

void win_kernel32_GetOEMCP(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  WRET(cpu, 0, 437);
}

void win_kernel32_IsValidCodePage(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  uint32_t cp = WA(cpu, 0);
  WRET(cpu, 1, (cp == 0 || cp == 1 || cp == 437 || cp == 1252 || cp == 65001 ||
                cp == 1200) ? TRUE : FALSE);
}

void win_kernel32_GetCPInfo(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  uint32_t cp = WA(cpu, 0), p = WA(cpu, 1);
  CPINFO ci;
  memset(&ci, 0, sizeof ci);
  ci.MaxCharSize = cp == 65001 ? 4 : (cp == 1200 ? 2 : 1);
  ci.DefaultChar[0] = '?';
  if (p && g_range(cpu, p, (uint32_t)sizeof ci)) memcpy(cpu->mem + p, &ci, sizeof ci);
  WRET(cpu, 2, TRUE);
}

void win_kernel32_GetUserDefaultLCID(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  WRET(cpu, 0, 0x0409);   /* en-US */
}

void win_kernel32_IsValidLocale(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  WRET(cpu, 2, TRUE);
}

void win_kernel32_EnumSystemLocalesA(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  /* no locale DB: report an empty enumeration */
  WRET(cpu, 2, TRUE);
}

static const char *locale_info(uint32_t lctype) {
  switch (lctype) {
    case LOCALE_SENGLANGUAGE: return "English";
    case LOCALE_SENGCOUNTRY: return "United States";
    case LOCALE_SABBREVCTRYNAME: return "USA";
    case LOCALE_IDEFAULTCODEPAGE: return "437";
    case LOCALE_IDEFAULTANSICODEPAGE: return "1252";
    case LOCALE_SDECIMAL: return ".";
    case LOCALE_STHOUSAND: return ",";
    default: return 0;
  }
}

void win_kernel32_GetLocaleInfoA(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  uint32_t lctype = WA(cpu, 1), buf = WA(cpu, 2), n = WA(cpu, 3);
  const char *s = locale_info(lctype);
  if (!s) { WRET(cpu, 4, 0); return; }
  unsigned len = (unsigned)strlen(s);
  if (!buf || !n) { WRET(cpu, 4, len + 1); return; }
  if (len + 1 > n) { WRET(cpu, 4, err(ERROR_INSUFFICIENT_BUFFER)); return; }
  for (unsigned i = 0; i <= len; i++)
    if (g_range(cpu, buf + i, 1)) cpu->mem[buf + i] = (uint8_t)s[i];
  WRET(cpu, 4, len + 1);
}

void win_kernel32_GetLocaleInfoW(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  uint32_t lctype = WA(cpu, 1), buf = WA(cpu, 2), n = WA(cpu, 3);
  const char *s = locale_info(lctype);
  if (!s || !buf || n < 2) { WRET(cpu, 4, s ? (uint32_t)(strlen(s) + 1) : 0); return; }
  unsigned i;
  for (i = 0; s[i]; i++) g_st16(cpu, buf + i * 2, (uint16_t)(uint8_t)s[i]);
  g_st16(cpu, buf + i * 2, 0);
  WRET(cpu, 4, i + 1);
}

/* ANSI (code page 1252) <-> UTF-16.  CP_UTF8 is handled properly because the
 * port's own file layer may hand us UTF-8 paths. */
static int utf8_decode(const char *s, unsigned len, unsigned *consumed) {
  const unsigned char *p = (const unsigned char *)s;
  if (!len) { *consumed = 0; return 0; }
  if (p[0] < 0x80) { *consumed = 1; return p[0]; }
  if ((p[0] & 0xE0) == 0xC0 && len >= 2) {
    *consumed = 2;
    return ((p[0] & 0x1F) << 6) | (p[1] & 0x3F);
  }
  if ((p[0] & 0xF0) == 0xE0 && len >= 3) {
    *consumed = 3;
    return ((p[0] & 0x0F) << 12) | ((p[1] & 0x3F) << 6) | (p[2] & 0x3F);
  }
  if ((p[0] & 0xF8) == 0xF0 && len >= 4) {
    *consumed = 4;
    return ((p[0] & 0x07) << 18) | ((p[1] & 0x3F) << 12) |
           ((p[2] & 0x3F) << 6) | (p[3] & 0x3F);
  }
  *consumed = 1;
  return 0xFFFD;
}

/* Minimal UTF-8 decoder that reads straight out of guest memory (no staging
 * buffer: freestanding PE frames must stay below one page). */
static int utf8_decode_g(cpu_t *c, uint32_t addr, uint32_t len, unsigned *used) {
  unsigned b0;
  if (!len) { *used = 0; return 0; }
  b0 = g_ld8(c, addr);
  if (b0 < 0x80) { *used = 1; return (int)b0; }
  if ((b0 & 0xE0) == 0xC0 && len >= 2) {
    *used = 2;
    return (int)(((b0 & 0x1F) << 6) | (g_ld8(c, addr + 1) & 0x3F));
  }
  if ((b0 & 0xF0) == 0xE0 && len >= 3) {
    *used = 3;
    return (int)(((b0 & 0x0F) << 12) | ((g_ld8(c, addr + 1) & 0x3F) << 6) |
                 (g_ld8(c, addr + 2) & 0x3F));
  }
  if ((b0 & 0xF8) == 0xF0 && len >= 4) {
    *used = 4;
    return (int)(((b0 & 0x07) << 18) | ((g_ld8(c, addr + 1) & 0x3F) << 12) |
                 ((g_ld8(c, addr + 2) & 0x3F) << 6) | (g_ld8(c, addr + 3) & 0x3F));
  }
  *used = 1;
  return 0xFFFD;
}

void win_kernel32_MultiByteToWideChar(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  uint32_t cp = WA(cpu, 0), flags = WA(cpu, 1), src = WA(cpu, 2),
           srclen = WA(cpu, 3), dst = WA(cpu, 4), dstlen = WA(cpu, 5);
  int nulterm = (srclen == 0xFFFFFFFFu);
  uint32_t slen = 0;
  uint32_t i, need = 0, out = 0;
  (void)flags;
  if (!src) { WRET(cpu, 6, 0); return; }
  if (nulterm) { while (g_ld8(cpu, src + slen)) slen++; }
  else slen = srclen;
  if (cp == 65001) {
    for (i = 0; i < slen;) {
      unsigned used = 0;
      utf8_decode_g(cpu, src + i, slen - i, &used);
      if (!used) break;
      i += used;
      need++;
    }
  } else {
    need = slen;
  }
  if (!dst || !dstlen) { WRET(cpu, 6, need + (nulterm ? 1u : 0u)); return; }
  if (cp == 65001) {
    for (i = 0; i < slen && out < dstlen;) {
      unsigned used = 0;
      int ch = utf8_decode_g(cpu, src + i, slen - i, &used);
      if (!used) break;
      i += used;
      if (ch > 0xFFFF) {
        if (out + 1 >= dstlen) break;
        ch -= 0x10000;
        g_st16(cpu, dst + out * 2, (uint16_t)(0xD800 + (ch >> 10)));
        out++;
        g_st16(cpu, dst + out * 2, (uint16_t)(0xDC00 + (ch & 0x3FF)));
        out++;
      } else {
        g_st16(cpu, dst + out * 2, (uint16_t)ch);
        out++;
      }
    }
  } else {
    for (; out < slen && out < dstlen; out++)
      g_st16(cpu, dst + out * 2, (uint16_t)g_ld8(cpu, src + out));
  }
  if (nulterm && out < dstlen) g_st16(cpu, dst + out * 2, 0), out++;
  WRET(cpu, 6, out);
}

void win_kernel32_WideCharToMultiByte(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  uint32_t cp = WA(cpu, 0), flags = WA(cpu, 1), src = WA(cpu, 2),
           srclen = WA(cpu, 3), dst = WA(cpu, 4), dstlen = WA(cpu, 5),
           defchar = WA(cpu, 6), useddef = WA(cpu, 7);
  int nulterm = (srclen == 0xFFFFFFFFu);
  uint32_t slen = 0, i, out = 0;
  char dflt = '?';
  int used_default = 0;
  (void)flags;
  if (!src) { WRET(cpu, 8, 0); return; }
  if (nulterm) { while (g_ld16(cpu, src + slen * 2)) slen++; }
  else slen = srclen;
  if (defchar && g_range(cpu, defchar, 1)) dflt = (char)g_ld8(cpu, defchar);
  if (useddef) g_st32(cpu, useddef, 0);
  if (!dst || !dstlen) { WRET(cpu, 8, slen + (nulterm ? 1u : 0u)); return; }
  for (i = 0; i < slen && out < dstlen; i++) {
    uint16_t ch = g_ld16(cpu, src + i * 2);
    if (cp == 65001) {
      if (ch < 0x80) {
        g_st8(cpu, dst + out++, (uint8_t)ch);
      } else if (ch < 0x800) {
        if (out + 2 > dstlen) break;
        g_st8(cpu, dst + out++, (uint8_t)(0xC0 | (ch >> 6)));
        g_st8(cpu, dst + out++, (uint8_t)(0x80 | (ch & 0x3F)));
      } else {
        if (out + 3 > dstlen) break;
        g_st8(cpu, dst + out++, (uint8_t)(0xE0 | (ch >> 12)));
        g_st8(cpu, dst + out++, (uint8_t)(0x80 | ((ch >> 6) & 0x3F)));
        g_st8(cpu, dst + out++, (uint8_t)(0x80 | (ch & 0x3F)));
      }
    } else {
      if (ch <= 0xFF) {
        g_st8(cpu, dst + out++, (uint8_t)ch);
      } else {
        used_default = 1;
        g_st8(cpu, dst + out++, (uint8_t)dflt);
      }
    }
  }
  if (useddef) g_st32(cpu, useddef, (uint32_t)used_default);
  if (nulterm && out < dstlen) g_st8(cpu, dst + out, 0), out++;
  WRET(cpu, 8, out);
}
/* ---- lstr* helpers ---- */
void win_kernel32_lstrlenA(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  uint32_t p = WA(cpu, 0);
  unsigned n = 0;
  if (p) while (g_ld8(cpu, p + n)) n++;
  WRET(cpu, 1, n);
}

void win_kernel32_lstrcpyA(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  uint32_t d = WA(cpu, 0), s = WA(cpu, 1);
  if (d && s) {
    unsigned i = 0;
    for (;;) {
      uint8_t ch = g_ld8(cpu, s + i);
      g_st8(cpu, d + i, ch);
      if (!ch) break;
      i++;
    }
  }
  WRET(cpu, 2, d);
}

void win_kernel32_lstrcpynA(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  uint32_t d = WA(cpu, 0), s = WA(cpu, 1), n = WA(cpu, 2);
  if (d && s && n) {
    unsigned i = 0;
    for (; i + 1 < n; i++) {
      uint8_t ch = g_ld8(cpu, s + i);
      g_st8(cpu, d + i, ch);
      if (!ch) break;
    }
    if (g_ld8(cpu, s + i)) g_st8(cpu, d + i, 0);
  }
  WRET(cpu, 3, d);
}

void win_kernel32_lstrcatA(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  uint32_t d = WA(cpu, 0), s = WA(cpu, 1);
  if (d && s) {
    unsigned dl = 0;
    while (g_ld8(cpu, d + dl)) dl++;
    for (unsigned i = 0;; i++) {
      uint8_t ch = g_ld8(cpu, s + i);
      g_st8(cpu, d + dl + i, ch);
      if (!ch) break;
    }
  }
  WRET(cpu, 2, d);
}

static int guest_strcmp(cpu_t *cpu, uint32_t a, uint32_t b, int ci, int maxn) {
  for (int i = 0; maxn < 0 || i < maxn; i++) {
    uint8_t ca = g_ld8(cpu, a + (uint32_t)i);
    uint8_t cb = g_ld8(cpu, b + (uint32_t)i);
    if (ci) {
      if (ca >= 'A' && ca <= 'Z') ca = (uint8_t)(ca + 32);
      if (cb >= 'A' && cb <= 'Z') cb = (uint8_t)(cb + 32);
    }
    if (ca != cb) return (int)ca - (int)cb;
    if (!ca) return 0;
  }
  return 0;
}

void win_kernel32_lstrcmpA(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  WRET(cpu, 2, (uint32_t)guest_strcmp(cpu, WA(cpu, 0), WA(cpu, 1), 0, -1));
}

void win_kernel32_lstrcmpiA(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  WRET(cpu, 2, (uint32_t)guest_strcmp(cpu, WA(cpu, 0), WA(cpu, 1), 1, -1));
}

void win_kernel32_CompareStringA(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  uint32_t flags = WA(cpu, 1), a = WA(cpu, 2), alen = WA(cpu, 3),
           b = WA(cpu, 4), blen = WA(cpu, 5);
  int ci = (flags & NORM_IGNORECASE) != 0;
  int an = (int)alen, bn = (int)blen;
  if (alen == 0xFFFFFFFFu) an = -1;
  if (blen == 0xFFFFFFFFu) bn = -1;
  int n = an >= 0 && bn >= 0 ? (an < bn ? an : bn) : -1;
  int r = guest_strcmp(cpu, a, b, ci, n);
  if (r == 0 && an >= 0 && bn >= 0 && an != bn) r = an < bn ? -1 : 1;
  WRET(cpu, 6, r < 0 ? (uint32_t)CSTR_LESS_THAN
           : r > 0 ? (uint32_t)CSTR_GREATER_THAN
                   : (uint32_t)CSTR_EQUAL);
}

void win_kernel32_CompareStringW(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  uint32_t flags = WA(cpu, 1), a = WA(cpu, 2), alen = WA(cpu, 3),
           b = WA(cpu, 4), blen = WA(cpu, 5);
  int ci = (flags & NORM_IGNORECASE) != 0;
  int an = (int)alen, bn = (int)blen;
  int n = an >= 0 && bn >= 0 ? (an < bn ? an : bn) : -1;
  if (alen == 0xFFFFFFFFu) an = -1;
  if (blen == 0xFFFFFFFFu) bn = -1;
  int r = 0;
  for (int i = 0; n < 0 || i < n; i++) {
    uint16_t ca = g_ld16(cpu, a + (uint32_t)i * 2);
    uint16_t cb = g_ld16(cpu, b + (uint32_t)i * 2);
    if (ci) {
      if (ca >= 'A' && ca <= 'Z') ca = (uint16_t)(ca + 32);
      if (cb >= 'A' && cb <= 'Z') cb = (uint16_t)(cb + 32);
    }
    if (ca != cb) { r = (int)ca - (int)cb; break; }
    if (!ca) break;
  }
  WRET(cpu, 6, r < 0 ? (uint32_t)CSTR_LESS_THAN
           : r > 0 ? (uint32_t)CSTR_GREATER_THAN
                   : (uint32_t)CSTR_EQUAL);
}

void win_kernel32_LCMapStringA(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  uint32_t flags = WA(cpu, 1), src = WA(cpu, 2), srclen = WA(cpu, 3),
           dst = WA(cpu, 4), dstlen = WA(cpu, 5);
  unsigned len = srclen == 0xFFFFFFFFu ? 0 : srclen;
  if (srclen == 0xFFFFFFFFu) while (g_ld8(cpu, src + len)) len++;
  if (!dst || !dstlen) { WRET(cpu, 6, len + 1); return; }
  unsigned out = 0;
  for (; out < len && out + 1 < dstlen; out++) {
    uint8_t ch = g_ld8(cpu, src + out);
    if (flags & LCMAP_UPPERCASE) ch = (uint8_t)((ch >= 'a' && ch <= 'z') ? ch - 32 : ch);
    if (flags & LCMAP_LOWERCASE) ch = (uint8_t)((ch >= 'A' && ch <= 'Z') ? ch + 32 : ch);
    g_st8(cpu, dst + out, ch);
  }
  g_st8(cpu, dst + out, 0);
  WRET(cpu, 6, out);
}

void win_kernel32_LCMapStringW(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  uint32_t flags = WA(cpu, 1), src = WA(cpu, 2), srclen = WA(cpu, 3),
           dst = WA(cpu, 4), dstlen = WA(cpu, 5);
  unsigned len = srclen == 0xFFFFFFFFu ? 0 : srclen;
  if (srclen == 0xFFFFFFFFu) while (g_ld16(cpu, src + len * 2)) len++;
  if (!dst || !dstlen) { WRET(cpu, 6, len + 1); return; }
  unsigned out = 0;
  for (; out < len && out + 1 < dstlen; out++) {
    uint16_t ch = g_ld16(cpu, src + out * 2);
    if (flags & LCMAP_UPPERCASE) ch = (uint16_t)((ch >= 'a' && ch <= 'z') ? ch - 32 : ch);
    if (flags & LCMAP_LOWERCASE) ch = (uint16_t)((ch >= 'A' && ch <= 'Z') ? ch + 32 : ch);
    g_st16(cpu, dst + out * 2, ch);
  }
  g_st16(cpu, dst + out * 2, 0);
  WRET(cpu, 6, out);
}

static uint16_t ctype1_of(uint16_t ch) {
  uint16_t f = 0;
  if (ch >= 'A' && ch <= 'Z') f |= 0x0001 | 0x0100;
  if (ch >= 'a' && ch <= 'z') f |= 0x0002 | 0x0100;
  if (ch >= '0' && ch <= '9') f |= 0x0004 | 0x0080;
  if (ch >= 'A' && ch <= 'F') f |= 0x0080;
  if (ch >= 'a' && ch <= 'f') f |= 0x0080;
  if (ch == ' ' || ch == '\t' || ch == '\n' || ch == '\r' || ch == 0x0B) f |= 0x0008;
  if (ch == ' ' || ch == '\t') f |= 0x0040;
  if (ch < 0x20 || ch == 0x7F) f |= 0x0020;
  if ((ch >= 0x21 && ch <= 0x2F) || (ch >= 0x3A && ch <= 0x40) ||
      (ch >= 0x5B && ch <= 0x60) || (ch >= 0x7B && ch <= 0x7E))
    f |= 0x0010;
  return f;
}

void win_kernel32_GetStringTypeA(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  uint32_t src = WA(cpu, 2), srclen = WA(cpu, 3), dst = WA(cpu, 4);
  unsigned len = srclen == 0xFFFFFFFFu ? 0 : srclen;
  if (srclen == 0xFFFFFFFFu) while (g_ld8(cpu, src + len)) len++;
  for (unsigned i = 0; i < len; i++) g_st16(cpu, dst + i * 2, ctype1_of(g_ld8(cpu, src + i)));
  WRET(cpu, 5, TRUE);
}

void win_kernel32_GetStringTypeW(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  /* 4 parameters: (dwInfoType, lpSrcStr, cchSrc, lpCharType) */
  uint32_t src = WA(cpu, 1), srclen = (uint32_t)(int32_t)WA(cpu, 2), dst = WA(cpu, 3);
  unsigned len = srclen == 0xFFFFFFFFu ? 0 : srclen;
  if (srclen == 0xFFFFFFFFu) while (g_ld16(cpu, src + len * 2)) len++;
  for (unsigned i = 0; i < len; i++)
    g_st16(cpu, dst + i * 2, ctype1_of(g_ld16(cpu, src + i * 2)));
  WRET(cpu, 4, TRUE);
}

/* ====================================================================== */
/* 18. Console, environment, module loading, misc                         */
/* ====================================================================== */
/* ---- writable process environment -------------------------------------
 * Windows has one environment block per process, and a value written with
 * SetEnvironmentVariableA must be visible to a later GetEnvironmentVariableA
 * from *any* module in that process.  The engine depends on this: the MCC/MRTC
 * object manager publishes the guest address of its shared object manager under
 * "MRTC_ObjectManagerGlobalAllocator:<pid>", so every module that carries its
 * own copy of MRTC (Enclave.exe, MCCDyn.dll, MSystem.dll, ...) attaches to the
 * same object manager instead of building a private one.
 *
 * With a write-through-less table each module glued the environment variable on
 * a private object manager: Enclave.exe registered the "SYSTEM" object in its
 * own registry, MSystem's registry was a different, empty one, and
 * CSystemCore::Create threw "No system." (MSystem_Core.cpp:172).
 *
 * WIN32_ENV_TRACE logs the MRTC_* hand-off (set + read) so the shared identity
 * can be verified from run_err.txt; set it to 0 to silence that diagnostic.
 * WIN32_ENV_WRITE_THROUGH is the fix itself, gated until the translator can
 * parse the hand-off value: it must become 1 together with the two x87 fixes
 * (fxch, fstp st(i)) described in port/work/REGISTRY_FINDINGS.md.  While it is
 * 0 the shim keeps the historical "writes are accepted but never visible"
 * behaviour, i.e. every module still builds a private object manager and the
 * engine stops exactly where it did before ("No system.").
 */
#define WIN32_ENV_TRACE 1
#define WIN32_ENV_WRITE_THROUGH 1
#define WIN32_ENV_VARS 64
#define WIN32_ENV_NAME 160
#define WIN32_ENV_VAL 512

typedef struct win32_env_entry {
  int used;
  char name[WIN32_ENV_NAME];
  char val[WIN32_ENV_VAL];
} win32_env_entry;

static win32_env_entry g_env_store[WIN32_ENV_VARS];

static int env_is_mrtc(const char *n) {
  return n[0] == 'M' && n[1] == 'R' && n[2] == 'T' && n[3] == 'C' && n[4] == '_';
}

/* The *value* of an MRTC object-manager variable is the decimal guest address
 * of the shared block; printing it is the whole point of the diagnostic. */
static void env_trace_mrtc(const char *op, const char *name, const char *val) {
#if WIN32_ENV_TRACE
  if (!env_is_mrtc(name)) return;
  if (val) win32_trace("kernel32", op, "\"%s\" = \"%s\"", name, val);
  else win32_trace("kernel32", op, "\"%s\" -> <not set>", name);
#else
  (void)op; (void)name; (void)val;
#endif
}

static win32_env_entry *env_dyn_find(const char *name) {
  for (int i = 0; i < WIN32_ENV_VARS; i++)
    if (g_env_store[i].used && win32_stricmp(g_env_store[i].name, name) == 0)
      return &g_env_store[i];
  return 0;
}

static const char *env_dyn_lookup(const char *name) {
  win32_env_entry *e = env_dyn_find(name);
  return e ? e->val : 0;
}

static void env_dyn_set(const char *name, const char *val) {
  win32_env_entry *e = env_dyn_find(name);
  if (!WIN32_ENV_WRITE_THROUGH) return;   /* pre-fix reproduction only */
  if (!val) {                 /* SetEnvironmentVariableA(..., NULL) deletes */
    if (e) e->used = 0;
    return;
  }
  for (int i = 0; !e && i < WIN32_ENV_VARS; i++)
    if (!g_env_store[i].used) e = &g_env_store[i];
  if (!e) e = &g_env_store[0];   /* table full: recycle the first slot */
  e->used = 1;
  win32_strlcpy(e->name, name, WIN32_ENV_NAME);
  win32_strlcpy(e->val, val, WIN32_ENV_VAL);
}

static const char *env_lookup(const char *name) {
  static const char *names[] = {
    "PATH", "TEMP", "TMP", "SystemRoot", "windir", "COMPUTERNAME",
    "USERNAME", "PROCESSOR_ARCHITECTURE", "OS", "NUMBER_OF_PROCESSORS",
    "PROCESSOR_LEVEL", "PROCESSOR_IDENTIFIER", "COMSPEC", "HOMEDRIVE",
    "HOMEPATH", "PROGRAMFILES", "USERPROFILE", 0
  };
  static const char *vals[] = {
    "C:\\WINDOWS;C:\\WINDOWS\\SYSTEM32", "C:\\TEMP", "C:\\TEMP",
    "C:\\WINDOWS", "C:\\WINDOWS", "ENCLAVE", "player", "x86", "Windows_NT",
    "1", "6", "x86 Family 6 Model 1 Stepping 1, GenuineIntel",
    "C:\\WINDOWS\\COMMAND.COM", "C:", "\\", "C:\\PROGRAM FILES",
    "C:\\DOCUMENTS AND SETTINGS\\PLAYER"
  };
  for (int i = 0; names[i]; i++)
    if (win32_stricmp(names[i], name) == 0) return vals[i];
  return 0;
}

void win_kernel32_OutputDebugStringA(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  char buf[512];
  g_strcpy_out(cpu, WA(cpu, 0), buf, sizeof buf);
  win32_logf("[guest] %s", buf);
  WEND(cpu, 1);
}

void win_kernel32_FormatMessageA(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  uint32_t flags = WA(cpu, 0), source = WA(cpu, 1), msgid = WA(cpu, 2),
           buf = WA(cpu, 4), n = WA(cpu, 5);
  char text[256];
  unsigned len;
  (void)source;
  len = (unsigned)win32_format(text, sizeof text, "Win32 error %u",
                               (unsigned)msgid);
  if (flags & 0x00001000u /*FORMAT_MESSAGE_ALLOCATE_BUFFER*/) {
    uint32_t outp = (uint32_t)buf;   /* lpBuffer is really an LPSTR* */
    uint32_t mem = win32_heap_alloc(cpu, 0, len + 1, 1);
    if (mem) {
      for (unsigned i = 0; i <= len; i++) g_st8(cpu, mem + i, (uint8_t)text[i]);
      g_st32(cpu, outp, mem);
      WRET(cpu, 7, len);
      return;
    }
    WRET(cpu, 7, 0);
    return;
  }
  if (!buf || n < len + 1) { WRET(cpu, 7, err(ERROR_INSUFFICIENT_BUFFER)); return; }
  for (unsigned i = 0; i <= len; i++) g_st8(cpu, buf + i, (uint8_t)text[i]);
  WRET(cpu, 7, len);
}

void win_kernel32_GetCommandLineA(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  const char *s = "Enclave.exe";
  unsigned len = (unsigned)strlen(s);
  if (g_str_cmdline) {
    for (unsigned i = 0; i <= len; i++)
      g_st8(cpu, g_str_cmdline + i, (uint8_t)s[i]);
    WRET(cpu, 0, g_str_cmdline);
    return;
  }
  WRET(cpu, 0, 0);
}

void win_kernel32_GetEnvironmentVariableA(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  char name[128];
  uint32_t buf = WA(cpu, 1), n = WA(cpu, 2);
  g_strcpy_out(cpu, WA(cpu, 0), name, sizeof name);
  /* values the game wrote come first: they are the process-wide ones */
  const char *v = env_dyn_lookup(name);
  if (!v) v = env_lookup(name);
  env_trace_mrtc("GetEnvironmentVariableA", name, v);
  if (!v) { os_tlsdata()->last_error = ERROR_ENVVAR_NOT_FOUND; WRET(cpu, 3, 0); return; }
  unsigned len = (unsigned)strlen(v);
  if (!buf || !n) { WRET(cpu, 3, len + 1); return; }
  if (len + 1 > n) { WRET(cpu, 3, err(ERROR_INSUFFICIENT_BUFFER) | (len + 1)); return; }
  for (unsigned i = 0; i <= len; i++) g_st8(cpu, buf + i, (uint8_t)v[i]);
  WRET(cpu, 3, len);
}

void win_kernel32_SetEnvironmentVariableA(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  /* A real write-through table: the engine's MRTC object manager hands the
   * address of its shared block from module to module through the environment,
   * so a write must be observable by the next read.  NULL deletes. */
  char name[128], val[WIN32_ENV_VAL];
  uint32_t vp = WA(cpu, 1);
  g_strcpy_out(cpu, WA(cpu, 0), name, sizeof name);
  if (vp) g_strcpy_out(cpu, vp, val, sizeof val); else val[0] = 0;
  env_dyn_set(name, vp ? val : 0);
  env_trace_mrtc("SetEnvironmentVariableA", name, vp ? val : 0);
  WRET(cpu, 2, TRUE);
}

void win_kernel32_GetEnvironmentStrings(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  static const char *names[] = { "PATH", "TEMP", "TMP", "SystemRoot",
                                 "COMPUTERNAME", "USERNAME", 0 };
  if (!g_str_env) { WRET(cpu, 0, 0); return; }
  unsigned off = 0;
  for (int i = 0; names[i]; i++) {
    unsigned nl = (unsigned)strlen(names[i]);
    unsigned vl = (unsigned)strlen(env_lookup(names[i]));
    if (off + nl + vl + 3 >= 2040) break;
    for (unsigned k = 0; k < nl; k++) g_st8(cpu, g_str_env + off++, (uint8_t)names[i][k]);
    g_st8(cpu, g_str_env + off++, '=');
    for (unsigned k = 0; k < vl; k++)
      g_st8(cpu, g_str_env + off++, (uint8_t)env_lookup(names[i])[k]);
    g_st8(cpu, g_str_env + off++, 0);
  }
  g_st8(cpu, g_str_env + off, 0);
  WRET(cpu, 0, g_str_env);
}

void win_kernel32_GetEnvironmentStringsW(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  static const char *names[] = { "PATH", "TEMP", "TMP", "SystemRoot",
                                 "COMPUTERNAME", "USERNAME", 0 };
  if (!g_str_env_w) { WRET(cpu, 0, 0); return; }
  unsigned off = 0;   /* in WCHARs */
  for (int i = 0; names[i]; i++) {
    const char *v = env_lookup(names[i]);
    unsigned nl = (unsigned)strlen(names[i]);
    unsigned vl = (unsigned)strlen(v);
    if (off + nl + vl + 3 >= 1600) break;
    for (unsigned k = 0; k < nl; k++)
      g_st16(cpu, g_str_env_w + off++ * 2, (uint16_t)(uint8_t)names[i][k]);
    g_st16(cpu, g_str_env_w + off++ * 2, '=');
    for (unsigned k = 0; k < vl; k++)
      g_st16(cpu, g_str_env_w + off++ * 2, (uint16_t)(uint8_t)v[k]);
    g_st16(cpu, g_str_env_w + off++ * 2, 0);
  }
  g_st16(cpu, g_str_env_w + off * 2, 0);
  WRET(cpu, 0, g_str_env_w);
}

void win_kernel32_FreeEnvironmentStringsA(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  WRET(cpu, 1, TRUE);
}

void win_kernel32_FreeEnvironmentStringsW(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  WRET(cpu, 1, TRUE);
}

void win_kernel32_GetStartupInfoA(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  uint32_t p = WA(cpu, 0);
  STARTUPINFOA si;
  if (!p) { WEND(cpu, 1); return; }
  memset(&si, 0, sizeof si);
  si.cb = (DWORD)sizeof si;
  si.dwFlags = 1;                /* STARTF_USESHOWWINDOW */
  si.wShowWindow = SW_SHOWNORMAL;
  si.hStdInput = g_std_handles[0];
  si.hStdOutput = g_std_handles[1];
  si.hStdError = g_std_handles[2];
  if (g_range(cpu, p, (uint32_t)sizeof si)) memcpy(cpu->mem + p, &si, sizeof si);
  WEND(cpu, 1);
}

void win_kernel32_GetStdHandle(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  uint32_t n = WA(cpu, 0);
  int idx = n == STD_INPUT_HANDLE ? 0 : n == STD_OUTPUT_HANDLE ? 1
          : n == STD_ERROR_HANDLE ? 2 : -1;
  WRET(cpu, 1, idx < 0 ? INVALID_HANDLE_VALUE : g_std_handles[idx]);
}

void win_kernel32_SetStdHandle(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  uint32_t n = WA(cpu, 0), h = WA(cpu, 1);
  int idx = n == STD_INPUT_HANDLE ? 0 : n == STD_OUTPUT_HANDLE ? 1
          : n == STD_ERROR_HANDLE ? 2 : -1;
  uint32_t prev = idx < 0 ? INVALID_HANDLE_VALUE : g_std_handles[idx];
  if (idx >= 0) g_std_handles[idx] = h;
  WRET(cpu, 2, prev);
}

void win_kernel32_SetHandleCount(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  WRET(cpu, 1, WA(cpu, 0));
}

/* ---------------------------------------------------------------- DllMain */
/* Windows calls a newly loaded DLL's entry point with DLL_PROCESS_ATTACH, and
 * the _DllMainCRTStartup() that sits there is what runs the module's C++
 * static initialisers.  The Starbreeze DLLs register their engine classes
 * (MSystem.dll: CSystemWin32, CLogFile, ...) from those static initialisers, so
 * a LoadLibraryA that only returns the mapped base leaves MRTC_GetClassContainer
 * with an empty class tree and CApplication::Create() later fails with
 * "Unable to instance CSystemWin32 object."  Emulate the attach step here. */
static uint32_t g_attached_dll[16];
static unsigned g_attached_count;

/* AddressOfEntryPoint of a module already mapped at `base` (its PE headers are
 * part of the mapped image), or 0 when there is no usable entry point. */
static uint32_t guest_pe_entry(cpu_t *cpu, uint32_t base) {
  if (g_ld16(cpu, base) != 0x5A4D) return 0;                 /* "MZ" */
  uint32_t nt = g_ld32(cpu, base + 0x3C);
  if (nt > 0x1000u) return 0;
  if (g_ld32(cpu, base + nt) != 0x00004550u) return 0;       /* "PE\0\0" */
  uint32_t opt = base + nt + 24;
  if (g_ld16(cpu, opt) != 0x10B) return 0;                   /* PE32 */
  uint32_t rva = g_ld32(cpu, opt + 16);
  return rva ? base + rva : 0;
}

/* Run `base`'s DllMain(hinstDLL, DLL_PROCESS_ATTACH, NULL) once. */
uint32_t win32_dll_attach_module(cpu_t *cpu, uint32_t base) {
  if (!base) return 0;
  for (unsigned i = 0; i < g_attached_count; i++) {
    if (g_attached_dll[i] == base) return 1;     /* already attached */
  }
  if (g_attached_count >= 16) return 0;
  /* record before the call so a LoadLibraryA issued from DllMain cannot
   * attach this module a second time */
  g_attached_dll[g_attached_count++] = base;
  uint32_t entry = guest_pe_entry(cpu, base);
  const char *mod = srec_module_name(base);
  win32_guest_call_fn fn = win32_get_guest_call();
  if (!entry || !fn) {
    win32_trace("kernel32", "DllMain", "%s: skipped (entry=%08x hook=%p)",
                mod ? mod : "?", (unsigned)entry, (const void *)fn);
    return 0;
  }
  /* host_guest_call() builds the callee frame by pushing args[0] first, so the
   * array reaches the guest in reverse order: args[2] is the first argument. */
  uint32_t args[3];
  args[0] = 0;                     /* lpvReserved */
  args[1] = 1;                     /* fdwReason = DLL_PROCESS_ATTACH */
  args[2] = base;                  /* hinstDLL */
  uint32_t ok = fn(cpu, entry, args, 3);
  win32_trace("kernel32", "DllMain", "%s!DllMain(PROCESS_ATTACH) %08x -> %u",
              mod ? mod : "?", (unsigned)entry, (unsigned)ok);
  return ok ? 1 : 0;
}

/* ------------------------------------------- Win32 system DLL pseudo handles */
/* The port has no guest image for the Windows system DLLs.  The game only uses
 * them to resolve exported functions at run time (MSystem's delay-load stubs ask
 * for user32!MessageBoxA/GetActiveWindow/GetLastActivePopup), and every such
 * function the game imports already has a guest-addressable import thunk.  A
 * "load" of a system DLL therefore hands back a pseudo handle, and
 * GetProcAddress maps name -> thunk of that DLL's import table. */
#define WIN32_SYS_DLL_HANDLE 0x0F000000u
#define WIN32_SYS_DLL_STRIDE 0x100u

/* case-insensitive compare of a bare table name ("user32") with a requested one
 * that may carry a directory and an extension ("C:\\...\\USER32.DLL") */
static int dll_name_eq(const char *table, const char *req) {
  const char *a = table, *b = req;
  if (!a || !b) return 0;
  for (const char *p = b; *p; p++)
    if (*p == '\\' || *p == '/') b = p + 1;
  while (*a && *b) {
    char ca = *a, cb = *b;
    if (cb == '.') break;                     /* ignore the request extension */
    if (ca >= 'A' && ca <= 'Z') ca = (char)(ca + 32);
    if (cb >= 'A' && cb <= 'Z') cb = (char)(cb + 32);
    if (ca != cb) return 0;
    a++; b++;
  }
  if (*a) return 0;
  return *b == 0 || *b == '.';
}

static const char *sys_dll_name(uint32_t h) {
  if (h < WIN32_SYS_DLL_HANDLE) return 0;
  if ((h - WIN32_SYS_DLL_HANDLE) % WIN32_SYS_DLL_STRIDE) return 0;
  unsigned d = (h - WIN32_SYS_DLL_HANDLE) / WIN32_SYS_DLL_STRIDE;
  return d < g_import_table_count ? g_import_tables[d].dll : 0;
}

static uint32_t sys_dll_load(const char *name) {
  for (unsigned d = 0; d < g_import_table_count; d++) {
    if (dll_name_eq(g_import_tables[d].dll, name))
      return WIN32_SYS_DLL_HANDLE + d * WIN32_SYS_DLL_STRIDE;
  }
  return 0;
}

static uint32_t sys_dll_export(uint32_t h, const char *name) {
  if (h < WIN32_SYS_DLL_HANDLE || !name) return 0;
  if ((h - WIN32_SYS_DLL_HANDLE) % WIN32_SYS_DLL_STRIDE) return 0;
  unsigned d = (h - WIN32_SYS_DLL_HANDLE) / WIN32_SYS_DLL_STRIDE;
  if (d >= g_import_table_count) return 0;
  const srec_import_table *t = &g_import_tables[d];
  for (unsigned i = 0; i < t->count; i++) {
    const char *a = t->descs[i].name, *b = name;
    if (!a) continue;
    while (*a && *a == *b) { a++; b++; }
    if (*a == 0 && *b == 0)
      return SREC_THUNK_BASE + (uint32_t)t->descs[i].thunk * SREC_THUNK_STRIDE;
  }
  return 0;
}

void win_kernel32_LoadLibraryA(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  char name[WIN32_PATH];
  g_strcpy_out(cpu, WA(cpu, 0), name, sizeof name);
  /* The game DLLs are already mapped in the guest image by the loader, so this
   * behaves like the real loader and hands back the guest base as the handle.
   * The engine's class registry (MRTC_CClassRegistry::LoadClassLibrary) requires
   * a non-zero handle here.  Like the real loader it also attaches the module
   * once, which is what registers its engine classes.  Note: WRET does not
   * return, so there is exactly one exit per path. */
  uint32_t base = srec_module_base(name);
  if (base) {
    win32_dll_attach_module(cpu, base);
    win32_trace("kernel32", "LoadLibraryA", "\"%s\" -> 0x%08x", name,
                (unsigned)base);
    WRET(cpu, 1, base);
    return;
  }
  /* Windows system DLL: only its import thunks exist here, but that is all the
   * game resolves out of them. */
  uint32_t sys = sys_dll_load(name);
  if (sys) {
    win32_trace("kernel32", "LoadLibraryA", "\"%s\" -> sys handle 0x%08x",
                name, (unsigned)sys);
    WRET(cpu, 1, sys);
    return;
  }
  win32_trace("kernel32", "LoadLibraryA", "\"%s\" -> NULL", name);
  WRET(cpu, 1, 0);
}

void win_kernel32_GetProcAddress(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  char name[128];
  uint32_t mod = WA(cpu, 0);
  uint32_t a = WA(cpu, 1);
  if (a < 0x10000u) {
    name[0] = 0;                     /* ordinal import: not used by this game */
  } else {
    g_strcpy_out(cpu, a, name, sizeof name);
  }
  uint32_t fn = 0;
  if (name[0]) {
    fn = srec_export_in_module(mod, name);       /* guest module export */
    if (!fn) fn = sys_dll_export(mod, name);     /* Win32 system DLL thunk */
  }
  const char *mn = srec_module_name(mod);
  if (!mn) mn = sys_dll_name(mod);
  if (fn) {
    win32_trace("kernel32", "GetProcAddress", "%s!%s -> 0x%08x",
                mn ? mn : "?", name, (unsigned)fn);
    WRET(cpu, 2, fn);
    return;
  }
  win32_trace("kernel32", "GetProcAddress", "%s!%s -> NULL",
              mn ? mn : "?", name);
  WRET(cpu, 2, err(ERROR_PROC_NOT_FOUND));
}

void win_kernel32_FreeLibrary(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  WRET(cpu, 1, TRUE);
}

void win_kernel32_IsBadReadPtr(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  uint32_t p = WA(cpu, 0), n = WA(cpu, 1);
  if (!p) { WRET(cpu, 2, FALSE); return; }
  WRET(cpu, 2, g_range(cpu, p, n ? n : 1) ? FALSE : TRUE);
}

void win_kernel32_IsBadWritePtr(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  uint32_t p = WA(cpu, 0), n = WA(cpu, 1);
  if (!p) { WRET(cpu, 2, FALSE); return; }
  WRET(cpu, 2, g_range(cpu, p, n ? n : 1) ? FALSE : TRUE);
}

void win_kernel32_IsBadCodePtr(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  uint32_t p = WA(cpu, 0);
  WRET(cpu, 1, (p && g_range(cpu, p, 1)) ? FALSE : TRUE);
}

/* Dump printable runs inside a guest buffer: the reason string of a thrown
 * MSVC exception object lives there. */
static void dump_guest_strings(struct cpu *cpu, uint32_t addr, uint32_t span,
                               const char *what) {
  if (!addr || !g_range(cpu, addr, span)) return;
  char run[128];
  unsigned n = 0;
  const char *base = (const char *)(cpu->mem + addr);
  for (uint32_t i = 0; i < span; i++) {
    char ch = base[i];
    int printable = (ch >= 32 && ch < 127) || ch == 0;
    if (printable && ch != 0) {
      if (n < sizeof run - 1) run[n++] = ch;
      continue;
    }
    if (n >= 6) {
      run[n] = 0;
      win32_logf("  %s+0x%02x: \"%s\"", what, (unsigned)i - n, run);
    }
    n = 0;
  }
  if (n >= 6) {
    run[n] = 0;
    win32_logf("  %s: \"%s\"", what, run);
  }
}





void win_kernel32_SetConsoleCtrlHandler(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  WRET(cpu, 2, TRUE);
}


void win_kernel32_FatalAppExitA(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  char buf[256];
  g_strcpy_out(cpu, WA(cpu, 1), buf, sizeof buf);
  win32_logf("win32: FatalAppExitA: %s", buf);
  WEND(cpu, 2);
  win32_shutdown();
  os_exit(3);
}

void win_kernel32_FindResourceA(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  WRET(cpu, 3, 0);
}
void win_kernel32_FindResourceW(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  WRET(cpu, 3, 0);
}
void win_kernel32_SizeofResource(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  WRET(cpu, 2, 0);
}
void win_kernel32_LoadResource(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  WRET(cpu, 2, 0);
}
void win_kernel32_LockResource(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  WRET(cpu, 1, 0);
}
void win_kernel32_LocalFree(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  uint32_t p = WA(cpu, 0);
  WRET(cpu, 1, win32_heap_free(cpu, 0, p) ? 0 : p);
}

/* ====================================================================== */
/* 19. advapi32: registry entry points                                    */
/* ====================================================================== */
static int32_t key_index_of(uint32_t hkey) {
  if (hkey == 0 || hkey >= 0x80000000u) return 0;   /* predefined root */
  {
    const win32_handle *e = win32_handle_getc(hkey, HT_KEY);
    return e ? e->value : -1;
  }
}

void win_advapi32_RegOpenKeyExA(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  char path[REG_KEY_PATH];
  uint32_t hkey = WA(cpu, 0), subp = WA(cpu, 1), out = WA(cpu, 4);
  char sub[REG_KEY_PATH];
  int32_t key = 0;
  if (subp) g_strcpy_out(cpu, subp, sub, sizeof sub);
  else sub[0] = 0;
  if (!win32_reg_path(hkey, sub, path, sizeof path)) {
    WRET(cpu, 5, err(ERROR_INVALID_HANDLE));
    return;
  }
  uint32_t rc = (uint32_t)win32_reg_open(path, 0, &key);
  if (rc != ERROR_SUCCESS) { WRET(cpu, 5, err(rc)); return; }
  if (out) g_st32(cpu, out, win32_handle_alloc(HT_KEY, key, 0));
  WRET(cpu, 5, ERROR_SUCCESS);
}

void win_advapi32_RegOpenKeyA(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  char path[REG_KEY_PATH], sub[REG_KEY_PATH];
  uint32_t hkey = WA(cpu, 0), subp = WA(cpu, 1), out = WA(cpu, 2);
  int32_t key = 0;
  if (subp) g_strcpy_out(cpu, subp, sub, sizeof sub);
  else sub[0] = 0;
  if (!win32_reg_path(hkey, sub, path, sizeof path)) {
    WRET(cpu, 3, err(ERROR_INVALID_HANDLE));
    return;
  }
  uint32_t rc = (uint32_t)win32_reg_open(path, 0, &key);
  if (rc != ERROR_SUCCESS) { WRET(cpu, 3, err(rc)); return; }
  if (out) g_st32(cpu, out, win32_handle_alloc(HT_KEY, key, 0));
  WRET(cpu, 3, ERROR_SUCCESS);
}

void win_advapi32_RegCreateKeyExA(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  char path[REG_KEY_PATH], sub[REG_KEY_PATH];
  uint32_t hkey = WA(cpu, 0), subp = WA(cpu, 1), out = WA(cpu, 7),
           disp = WA(cpu, 8);
  int32_t key = 0;
  int existed;
  if (subp) g_strcpy_out(cpu, subp, sub, sizeof sub);
  else sub[0] = 0;
  if (!win32_reg_path(hkey, sub, path, sizeof path)) {
    WRET(cpu, 9, err(ERROR_INVALID_HANDLE));
    return;
  }
  existed = win32_reg_open(path, 0, &key) == ERROR_SUCCESS;
  uint32_t rc = (uint32_t)win32_reg_open(path, 1, &key);
  if (rc != ERROR_SUCCESS) { WRET(cpu, 9, err(rc)); return; }
  if (out) g_st32(cpu, out, win32_handle_alloc(HT_KEY, key, 0));
  if (disp) g_st32(cpu, disp, existed ? REG_OPENED_EXISTING_KEY : REG_CREATED_NEW_KEY);
  WRET(cpu, 9, ERROR_SUCCESS);
}

void win_advapi32_RegQueryValueExA(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  uint32_t hkey = WA(cpu, 0), namep = WA(cpu, 1), typep = WA(cpu, 3),
           datap = WA(cpu, 4), sizep = WA(cpu, 5);
  char name[REG_NAME_MAX];
  int32_t key = key_index_of(hkey);
  if (key < 0) { WRET(cpu, 6, err(ERROR_INVALID_HANDLE)); return; }
  if (namep) g_strcpy_out(cpu, namep, name, sizeof name);
  else name[0] = 0;
  uint32_t type = 0, size = 0;
  if (sizep) size = g_ld32(cpu, sizep);
  int before = (int)size;
  uint32_t rc = (uint32_t)win32_reg_query(key, name, &type, 0, &size);
  if (rc != ERROR_SUCCESS && rc != ERROR_MORE_DATA) { WRET(cpu, 6, err(rc)); return; }
  /* second pass with the caller's buffer (or discard when size is 0) */
  uint32_t avail = (uint32_t)before < size ? (uint32_t)before : size;
  (void)avail;
  if (datap && before > 0 && g_range(cpu, datap, (uint32_t)before)) {
    uint32_t tmp = (uint32_t)before;
    win32_reg_query(key, name, &type, cpu->mem + datap, &tmp);
    before = (int)tmp;
  }
  if (typep) g_st32(cpu, typep, type);
  if (sizep) g_st32(cpu, sizep, size);
  WRET(cpu, 6, rc);
}

void win_advapi32_RegSetValueExA(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  uint32_t hkey = WA(cpu, 0), namep = WA(cpu, 1), type = WA(cpu, 3),
           datap = WA(cpu, 4), size = WA(cpu, 5);
  char name[REG_NAME_MAX];
  int32_t key = key_index_of(hkey);
  if (key < 0) { WRET(cpu, 6, err(ERROR_INVALID_HANDLE)); return; }
  if (namep) g_strcpy_out(cpu, namep, name, sizeof name);
  else name[0] = 0;
  if (size > REG_DATA_MAX) { WRET(cpu, 6, err(ERROR_NOT_ENOUGH_MEMORY)); return; }
  if (size && datap && !g_range(cpu, datap, size)) {
    WRET(cpu, 6, err(ERROR_INVALID_PARAMETER));
    return;
  }
  uint32_t rc = (uint32_t)win32_reg_set(key, name, type,
                                        datap ? cpu->mem + datap : 0, size);
  WRET(cpu, 6, err(rc));
}

void win_advapi32_RegCloseKey(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  uint32_t hkey = WA(cpu, 0);
  if (hkey < 0x80000000u) win32_handle_free(hkey);
  WRET(cpu, 1, ERROR_SUCCESS);
}

void win_advapi32_RegDeleteKeyA(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  char path[REG_KEY_PATH], sub[REG_KEY_PATH];
  uint32_t hkey = WA(cpu, 0), subp = WA(cpu, 1);
  if (subp) g_strcpy_out(cpu, subp, sub, sizeof sub);
  else sub[0] = 0;
  if (!win32_reg_path(hkey, sub, path, sizeof path)) {
    WRET(cpu, 2, err(ERROR_INVALID_HANDLE));
    return;
  }
  WRET(cpu, 2, err((uint32_t)win32_reg_delete_key(path)));
}

void win_advapi32_RegDeleteValueA(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  char name[REG_NAME_MAX];
  int32_t key = key_index_of(WA(cpu, 0));
  if (key < 0) { WRET(cpu, 2, err(ERROR_INVALID_HANDLE)); return; }
  g_strcpy_out(cpu, WA(cpu, 1), name, sizeof name);
  WRET(cpu, 2, err((uint32_t)win32_reg_delete_value(key, name)));
}

void win_advapi32_RegEnumKeyExA(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  uint32_t hkey = WA(cpu, 0), index = WA(cpu, 1), namep = WA(cpu, 2),
           namelenp = WA(cpu, 3);
  char name[REG_KEY_PATH];
  int32_t key = key_index_of(hkey);
  if (key < 0) { WRET(cpu, 8, err(ERROR_INVALID_HANDLE)); return; }
  uint32_t cap = namelenp ? g_ld32(cpu, namelenp) : 0;
  uint32_t rc = (uint32_t)win32_reg_enum_key(key, index, name, sizeof name);
  if (rc != ERROR_SUCCESS) { WRET(cpu, 8, err(rc)); return; }
  unsigned len = (unsigned)strlen(name);
  if (namep && cap > len) {
    for (unsigned i = 0; i <= len; i++) g_st8(cpu, namep + i, (uint8_t)name[i]);
  }
  if (namelenp) g_st32(cpu, namelenp, len);
  WRET(cpu, 8, ERROR_SUCCESS);
}

void win_advapi32_RegEnumValueA(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  uint32_t hkey = WA(cpu, 0), index = WA(cpu, 1), namep = WA(cpu, 2),
           namelenp = WA(cpu, 3), typep = WA(cpu, 5), datap = WA(cpu, 6),
           sizep = WA(cpu, 7);
  char name[REG_NAME_MAX];
  int32_t key = key_index_of(hkey);
  uint32_t type = 0, size = sizep ? g_ld32(cpu, sizep) : 0;
  uint32_t namecap = namelenp ? g_ld32(cpu, namelenp) : 0;
  if (key < 0) { WRET(cpu, 8, err(ERROR_INVALID_HANDLE)); return; }
  uint32_t rc = (uint32_t)win32_reg_enum_value(
      key, index, name, sizeof name, &type,
      datap && size ? cpu->mem + datap : 0, &size);
  if (rc != ERROR_SUCCESS) { WRET(cpu, 8, err(rc)); return; }
  unsigned len = (unsigned)strlen(name);
  if (namep && namecap > len)
    for (unsigned i = 0; i <= len; i++) g_st8(cpu, namep + i, (uint8_t)name[i]);
  if (namelenp) g_st32(cpu, namelenp, len);
  if (typep) g_st32(cpu, typep, type);
  if (sizep) g_st32(cpu, sizep, size);
  WRET(cpu, 8, ERROR_SUCCESS);
}

void win_advapi32_RegFlushKey(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  win32_reg_flush();
  WRET(cpu, 1, ERROR_SUCCESS);
}

/*__PART_END__*/


/*__PART_END__*/
