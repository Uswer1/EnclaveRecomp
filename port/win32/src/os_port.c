/* os_port.c -- the only platform-specific file in the shim.
 *
 * Two implementations of the same tiny OS layer:
 *
 *   _WIN32  : freestanding Win32 (no CRT at all).  Used to build and run the
 *             unit test natively on the developer's Windows machine.  Every
 *             entry point is imported straight from kernel32.dll.
 *   else    : POSIX/Android (open/read/write/pthread/clock_gettime), the
 *             target for the ARM64 APK.
 *
 * The shim's own logic never calls a libc or OS function directly, so this is
 * the single place to port.  The os_* names avoid clashing with the Win32 API
 * that the *guest* sees (those live behind win_<dll>_<name> stubs).
 */
#include "win32_internal.h"
#include "srec.h"

/* prototypes for the bits shared by both halves */
void os_port_init(void);
void *os_alloc_native(unsigned n, int zero);
void os_free_native(void *p);
int os_thread_release(int slot);

#if defined(_WIN32)

/* ====================================================================== */
/*  Windows: freestanding, kernel32 imports only (no CRT, no libc)        */
/* ====================================================================== */
#define OSAPI __declspec(dllimport)

OSAPI void *__stdcall CreateFileA(const char *, unsigned, unsigned, void *,
                                  unsigned, unsigned, void *);
OSAPI int __stdcall ReadFile(void *, void *, unsigned, unsigned *, void *);
OSAPI int __stdcall WriteFile(void *, const void *, unsigned, unsigned *, void *);
OSAPI unsigned __stdcall SetFilePointer(void *, int, int *, unsigned);
OSAPI int __stdcall SetEndOfFile(void *);
OSAPI unsigned __stdcall GetFileSize(void *, unsigned *);
OSAPI int __stdcall CloseHandle(void *);
OSAPI int __stdcall DeleteFileA(const char *);
OSAPI int __stdcall MoveFileA(const char *, const char *);
OSAPI unsigned __stdcall GetFileAttributesA(const char *);
OSAPI int __stdcall CreateDirectoryA(const char *, void *);
OSAPI int __stdcall RemoveDirectoryA(const char *);
OSAPI unsigned __stdcall GetCurrentDirectoryA(unsigned, char *);
OSAPI int __stdcall SetCurrentDirectoryA(const char *);
OSAPI void *__stdcall FindFirstFileA(const char *, void *);
OSAPI int __stdcall FindNextFileA(void *, void *);
OSAPI int __stdcall FindClose(void *);
OSAPI void __stdcall Sleep(unsigned);
OSAPI unsigned __stdcall GetTickCount(void);
OSAPI int __stdcall QueryPerformanceCounter(int64_t *);
OSAPI int __stdcall QueryPerformanceFrequency(int64_t *);
OSAPI void __stdcall GetSystemTimeAsFileTime(void *);
OSAPI void *__stdcall CreateThread(void *, unsigned,
                                   unsigned (__stdcall *)(void *), void *,
                                   unsigned, unsigned *);
OSAPI unsigned __stdcall WaitForSingleObject(void *, unsigned);
OSAPI int __stdcall SetThreadPriority(void *, int);
OSAPI unsigned __stdcall GetCurrentThreadId(void);
OSAPI void __stdcall ExitThread(unsigned);
OSAPI void __stdcall ExitProcess(unsigned);
OSAPI unsigned __stdcall TlsAlloc(void);
OSAPI int __stdcall TlsFree(unsigned);
OSAPI void *__stdcall TlsGetValue(unsigned);
OSAPI int __stdcall TlsSetValue(unsigned, void *);
OSAPI void *__stdcall GetStdHandle(unsigned);
OSAPI unsigned __stdcall GetCurrentProcessId(void);
OSAPI unsigned __stdcall GetLastError(void);

#define OS_INVALID_HANDLE ((void *)(intptr_t)-1)
#define OS_INFINITE 0xFFFFFFFFu

/* ---- the four libc primitives this build cannot import ---- */
void *memcpy(void *dst, const void *src, size_t n) {
  unsigned char *d = (unsigned char *)dst;
  const unsigned char *s = (const unsigned char *)src;
  while (n--) *d++ = *s++;
  return dst;
}
void *memmove(void *dst, const void *src, size_t n) {
  unsigned char *d = (unsigned char *)dst;
  const unsigned char *s = (const unsigned char *)src;
  if (d < s) { while (n--) *d++ = *s++; }
  else { d += n; s += n; while (n--) *--d = *--s; }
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
  for (; n; n--, x++, y++) if (*x != *y) return (int)*x - (int)*y;
  return 0;
}
size_t strlen(const char *s) { size_t n = 0; while (s[n]) n++; return n; }
int strcmp(const char *a, const char *b) {
  while (*a && *a == *b) { a++; b++; }
  return (int)(unsigned char)*a - (int)(unsigned char)*b;
}
int strncmp(const char *a, const char *b, size_t n) {
  for (; n; n--, a++, b++) {
    if (*a != *b) return (int)(unsigned char)*a - (int)(unsigned char)*b;
    if (!*a) break;
  }
  return 0;
}
char *strncpy(char *d, const char *s, size_t n) {
  size_t i = 0;
  for (; i < n && s[i]; i++) d[i] = s[i];
  for (; i < n; i++) d[i] = 0;
  return d;
}
char *strcpy(char *d, const char *s) {
  char *r = d;
  while ((*d++ = *s++) != 0) { }
  return r;
}

/* ---- files ---- */
int os_open(const char *path, unsigned flags, os_file *out) {
  unsigned access = 0, disp;  if (flags & OS_READ) access |= 0x80000000u;   /* GENERIC_READ  */
  if (flags & OS_WRITE) access |= 0x40000000u;  /* GENERIC_WRITE */
  if (!access) access = 0x80000000u;
  if (flags & OS_EXCL) disp = 1;                                /* CREATE_NEW    */
  else if ((flags & OS_CREATE) && (flags & OS_TRUNC)) disp = 2;  /* CREATE_ALWAYS */
  else if (flags & OS_CREATE) disp = 4;                          /* OPEN_ALWAYS   */
  else if (flags & OS_TRUNC) disp = 5;                           /* TRUNCATE_EXIST */
  else disp = 3;                                                 /* OPEN_EXISTING */
  void *h = CreateFileA(path, access, 3 /*SHARE_READ|WRITE*/, 0, disp,
                        0x80 /*FILE_ATTRIBUTE_NORMAL*/, 0);
  if (h == OS_INVALID_HANDLE) return -1;
  if (flags & OS_APPEND) {
    int hi = 0;
    SetFilePointer(h, 0, &hi, 2 /*FILE_END*/);
  }
  out->h = (intptr_t)h;
  return 0;
}
int os_last_native_error(void) { return (int)GetLastError(); }
int os_close(os_file *f) {
  if (!f->h) return -1;
  int ok = CloseHandle((void *)f->h);
  f->h = 0;
  return ok ? 0 : -1;
}
int os_read(os_file *f, void *buf, uint32_t n, uint32_t *got) {
  unsigned g = 0;
  if (!f->h) { if (got) *got = 0; return -1; }
  if (!ReadFile((void *)f->h, buf, n, &g, 0)) { if (got) *got = 0; return -1; }
  if (got) *got = g;
  return 0;
}
int os_write(os_file *f, const void *buf, uint32_t n, uint32_t *wrote) {
  unsigned w = 0;
  if (!f->h) { if (wrote) *wrote = 0; return -1; }
  if (!WriteFile((void *)f->h, buf, n, &w, 0)) { if (wrote) *wrote = 0; return -1; }
  if (wrote) *wrote = w;
  return 0;
}
int64_t os_seek(os_file *f, int64_t off, int whence) {
  int hi = (int)(off >> 32);
  unsigned lo = SetFilePointer((void *)f->h, (int)(off & 0xFFFFFFFF), &hi,
                              (unsigned)whence);
  int64_t r = ((int64_t)hi << 32) | (uint32_t)lo;
  return r;
}
int64_t os_size(os_file *f) {
  unsigned hi = 0;
  unsigned lo = GetFileSize((void *)f->h, &hi);
  return ((int64_t)hi << 32) | lo;
}
int os_truncate(os_file *f, int64_t size) {
  int hi = (int)(size >> 32);
  SetFilePointer((void *)f->h, (int)(size & 0xFFFFFFFF), &hi, 0);
  return SetEndOfFile((void *)f->h) ? 0 : -1;
}
int os_flush(os_file *f) { (void)f; return 0; }
int os_delete(const char *path) { return DeleteFileA(path) ? 0 : -1; }
int os_rename(const char *from, const char *to) {
  return MoveFileA(from, to) ? 0 : -1;
}

/* WIN32_FIND_DATAA prefix; only the fields we consume are named. */
typedef struct {
  unsigned attr;
  unsigned char times[24];        /* ftCreation / ftAccess / ftWrite */
  unsigned size_hi, size_lo;
  unsigned reserved0, reserved1;
  char name[MAX_PATH];
  char alt[14];
} os_find_data;

typedef struct {
  void *h;              /* the FindFirstFile handle (never the data buffer) */
  os_find_data fd;
  int done;
} os_dir_win;

int os_stat_path(const char *path, os_stat_t *st) {
  unsigned a = GetFileAttributesA(path);
  if (a == 0xFFFFFFFFu) return -1;
  st->attr_dir = (a & 0x10) ? 1u : 0u;
  st->size = 0;
  st->mtime_100ns = 0;
  if (!st->attr_dir) {
    void *h = CreateFileA(path, 0x80000000u, 3, 0, 3, 0x80, 0);
    if (h != OS_INVALID_HANDLE) {
      unsigned hi = 0;
      unsigned lo = GetFileSize(h, &hi);
      st->size = ((uint64_t)hi << 32) | lo;
      CloseHandle(h);
    }
  }
  return 0;
}
int os_mkdir(const char *path) { return CreateDirectoryA(path, 0) ? 0 : -1; }
int os_rmdir(const char *path) { return RemoveDirectoryA(path) ? 0 : -1; }
int os_mkdir_p(const char *path) {
  char tmp[WIN32_PATH];
  unsigned n = win32_strlcpy(tmp, path, sizeof tmp);
  if (n >= sizeof tmp) return -1;
  for (unsigned i = 1; i < n; i++) {
    if (tmp[i] != '/' && tmp[i] != '\\') continue;
    char save = tmp[i];
    tmp[i] = 0;
    if (tmp[0]) os_mkdir(tmp);
    tmp[i] = save;
  }
  return os_mkdir(tmp);
}
void *os_opendir(const char *path) {
  char pat[WIN32_PATH];
  unsigned n = win32_strlcpy(pat, path, sizeof pat);
  if (n >= sizeof pat) return 0;
  if (n && pat[n - 1] != '/' && pat[n - 1] != '\\') {
    if (n + 2 >= sizeof pat) return 0;
    pat[n++] = '\\';
    pat[n] = 0;
  }
  if (n + 2 >= sizeof pat) return 0;
  pat[n++] = '*';
  pat[n] = 0;
  os_dir_win *d = (os_dir_win *)os_alloc_native(sizeof(os_dir_win), 1);
  if (!d) return 0;
  d->h = FindFirstFileA(pat, &d->fd);
  if (d->h == OS_INVALID_HANDLE) { os_free_native(d); return 0; }
  d->done = 0;
  return d;
}
int os_readdir(void *d, char *name, unsigned cap, int *is_dir) {
  os_dir_win *dir = (os_dir_win *)d;
  if (!dir || dir->done) return 0;
  win32_strlcpy(name, dir->fd.name, cap);
  if (is_dir) *is_dir = (dir->fd.attr & 0x10) ? 1 : 0;
  if (!FindNextFileA(dir->h, &dir->fd)) dir->done = 1;
  return 1;
}
void os_closedir(void *d) {
  os_dir_win *dir = (os_dir_win *)d;
  if (!dir) return;
  if (dir->h && dir->h != OS_INVALID_HANDLE) FindClose(dir->h);
  os_free_native(dir);
}

/* ---- time ---- */
void os_sleep_ms(unsigned ms) { Sleep(ms ? ms : 1); }
uint64_t os_tick_ms(void) { return (uint64_t)GetTickCount(); }
uint64_t os_perf_counter(void) {
  if (srec_vclock) return srec_vclock_query();
  int64_t v = 0;
  QueryPerformanceCounter(&v);
  return (uint64_t)v;
}
uint64_t os_perf_freq(void) {
  int64_t v = 0;
  QueryPerformanceFrequency(&v);
  return (uint64_t)(v > 0 ? v : 1);
}
uint64_t os_utc_filetime(void) {
  uint64_t v = 0;
  GetSystemTimeAsFileTime(&v);
  return v;
}
unsigned os_thread_self_id(void) { return GetCurrentThreadId(); }
unsigned os_random_seed(void) {
  return GetTickCount() ^ (GetCurrentProcessId() * 2654435761u);
}
void srec_os_write(const char *s, unsigned n);
void os_write_stdout(const char *s, unsigned n) { srec_os_write(s, n); }
/* Write straight to the platform sink: calling WriteFile here would re-enter the
 * shim, find no console handle and drop the text (this used to silence every
 * win32 log line on the device). */
void srec_os_write(const char *s, unsigned n);
void os_write_stderr(const char *s, unsigned n) { srec_os_write(s, n); }
void os_exit(int code) { ExitProcess((unsigned)code); for (;;) { } }

/* ---- native scratch allocator (shim bookkeeping only, never guest data) ---- */
static unsigned char g_native_arena[256u * 1024u];
static unsigned g_native_used;
void *os_alloc_native(unsigned n, int zero) {
  unsigned n2 = (n + 15u) & ~15u;
  if (g_native_used + n2 > sizeof g_native_arena) return 0;
  void *p = g_native_arena + g_native_used;
  g_native_used += n2;
  if (zero) memset(p, 0, n2);
  return p;
}
void os_free_native(void *p) { (void)p; }

/* ---- threads ---- */
#define OS_MAX_THREADS 48
typedef struct {
  volatile int used;
  intptr_t h;
  volatile int done;
} os_thread_slot;
static os_thread_slot g_slots[OS_MAX_THREADS];
static os_lock g_slot_lock;
typedef struct { void (*fn)(void *); void *arg; int slot; } os_thread_start_t;
static os_thread_start_t g_starts[OS_MAX_THREADS];

static unsigned __stdcall os_thread_tramp(void *p) {
  os_thread_start_t *s = (os_thread_start_t *)p;
  s->fn(s->arg);
  g_slots[s->slot].done = 1;
  return 0;
}
int os_thread_start(void (*fn)(void *), void *arg, int prio) {
  os_lock_enter(&g_slot_lock, 0xFFFFFFFFu);
  int slot = -1;
  for (int i = 0; i < OS_MAX_THREADS; i++)
    if (!g_slots[i].used) { slot = i; break; }
  if (slot < 0) { os_lock_leave(&g_slot_lock); return -1; }
  g_slots[slot].used = 1;
  g_slots[slot].done = 0;
  g_starts[slot].fn = fn;
  g_starts[slot].arg = arg;
  g_starts[slot].slot = slot;
  unsigned tid = 0;
  /* Guest threads nest a dispatch per exception handler (see the SEH layer), so
   * 256 KiB is not enough: the thread died and the engine waited for it forever. */
  void *h = CreateThread(0, 32u * 1024u * 1024u, os_thread_tramp, &g_starts[slot],
                         0, &tid);
  if (!h) { g_slots[slot].used = 0; os_lock_leave(&g_slot_lock); return -1; }
  g_slots[slot].h = (intptr_t)h;
  os_lock_leave(&g_slot_lock);
  (void)prio;
  return slot;
}
int os_thread_wait(int slot, unsigned timeout_ms) {
  if (slot < 0 || slot >= OS_MAX_THREADS || !g_slots[slot].used) return 1;
  if (g_slots[slot].done) return 0;
  unsigned r = WaitForSingleObject((void *)g_slots[slot].h,
                                   timeout_ms == 0xFFFFFFFFu ? 0xFFFFFFFFu
                                                            : timeout_ms);
  if (r == 0) g_slots[slot].done = 1;
  return r == 0 ? 0 : 1;
}
int os_thread_set_prio(int slot, int prio) {
  if (slot < 0 || slot >= OS_MAX_THREADS) return -1;
  return SetThreadPriority((void *)g_slots[slot].h, prio) ? 0 : -1;
}
void os_thread_leave(void) { ExitThread(0); for (;;) { } }
int os_thread_release(int slot) {
  if (slot < 0 || slot >= OS_MAX_THREADS) return -1;
  os_lock_enter(&g_slot_lock, 0xFFFFFFFFu);
  if (g_slots[slot].used) {
    if (!g_slots[slot].done)
      WaitForSingleObject((void *)g_slots[slot].h, 0xFFFFFFFFu);
    CloseHandle((void *)g_slots[slot].h);
    g_slots[slot].used = 0;
  }
  os_lock_leave(&g_slot_lock);
  return 0;
}

/* ---- recursive locks (portable spin + owner, Windows-CS semantics) ---- */
void os_lock_init(os_lock *l) { l->state = 0; l->owner = 0; l->depth = 0; }


int os_lock_enter(os_lock *l, unsigned timeout_ms) {
  unsigned self = os_thread_self_id();
  if (l->owner == (int32_t)self && l->depth > 0) { l->depth++; return 0; }
  uint64_t start = os_tick_ms();
  for (;;) {
    int32_t expect = 0;
    if (__atomic_compare_exchange_n(&l->state, &expect, 1, 0,
                                    __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
      l->owner = (int32_t)self;
      l->depth = 1;
      return 0;
    }
    if (timeout_ms != 0xFFFFFFFFu && os_tick_ms() - start >= timeout_ms)
      return 1;
    /* measured: spinning here saturates three cores and makes no progress, while the plain
     * 1 ms retry lets the engine advance at a low CPU share */
    os_sleep_ms(1);
  }
}
void os_lock_leave(os_lock *l) {
  if (l->depth > 1) { l->depth--; return; }
  l->depth = 0;
  l->owner = 0;
  __atomic_store_n(&l->state, 0, __ATOMIC_RELEASE);
}
void os_lock_destroy(os_lock *l) { (void)l; }

/* ---- per-thread data ---- */
static unsigned g_tls_slot = 0xFFFFFFFFu;
#define OS_TDATA_MAX 64
static os_thread_data g_tdata_pool[OS_TDATA_MAX];
static volatile int g_tdata_used[OS_TDATA_MAX];
os_thread_data *os_tlsdata(void) {
  if (g_tls_slot == 0xFFFFFFFFu) g_tls_slot = TlsAlloc();
  if (g_tls_slot != 0xFFFFFFFFu) {
    void *p = TlsGetValue(g_tls_slot);
    if (p) return (os_thread_data *)p;
  }
  for (int i = 0; i < OS_TDATA_MAX; i++) {
    int expect = 0;
    if (__atomic_compare_exchange_n(&g_tdata_used[i], &expect, 1, 0,
                                    __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
      memset(&g_tdata_pool[i], 0, sizeof g_tdata_pool[i]);
      g_tdata_pool[i].tid = GetCurrentThreadId();
      if (g_tls_slot != 0xFFFFFFFFu) TlsSetValue(g_tls_slot, &g_tdata_pool[i]);
      return &g_tdata_pool[i];
    }
  }
  return &g_tdata_pool[0];
}

#else   /* ==================== POSIX / Android ==================== */

#include <fcntl.h>
#include <unistd.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <dirent.h>
#include <strings.h>
#include <stdio.h>
/* freestanding build: declare what the NDK headers did not pull in */
char *strchr(const char *s, int c);
int snprintf(char *dst, unsigned long cap, const char *fmt, ...);
#include <time.h>
#include <errno.h>
#include <pthread.h>

#define OS_INFINITE 0xFFFFFFFFu

/* Windows paths are case-insensitive, Android's filesystem is not.  The game asks for
 * "C:\Sbz1\FONTS\MINIFONT2.XFC" while the shipped file is "Sbz1/Fonts/MiniFont2.XFC",
 * so an exact open fails and the engine reports "CStream_Disk::Open ... Line 72".
 * Resolve each component by scanning the directory when the exact name is missing. */
#include <dirent.h>
static int ci_match(const char *dir, const char *want, char *out, size_t cap) {
  DIR *d;
  struct dirent *e;
  size_t n = strlen(want);
  d = opendir(dir[0] ? dir : "/");
  if (!d) return 0;
  while ((e = readdir(d)) != 0) {
    if (strlen(e->d_name) != n) continue;
    if (strcasecmp(e->d_name, want) != 0) continue;
    snprintf(out, cap, "%s", e->d_name);
    closedir(d);
    return 1;
  }
  closedir(d);
  return 0;
}

#define CI_CACHE 256
static struct { char from[192]; char to[192]; } ci_cache[CI_CACHE];
static unsigned ci_cache_n;

static int ci_cache_get(const char *path, char *out, size_t cap) {
  for (unsigned i = 0; i < ci_cache_n; i++)
    if (strcmp(ci_cache[i].from, path) == 0) {
      snprintf(out, cap, "%s", ci_cache[i].to);
      return 1;
    }
  return 0;
}

static void ci_cache_put(const char *from, const char *to) {
  unsigned i;
  if (ci_cache_n >= CI_CACHE) return;
  if (strlen(from) >= sizeof ci_cache[0].from) return;
  if (strlen(to) >= sizeof ci_cache[0].to) return;
  i = ci_cache_n++;
  snprintf(ci_cache[i].from, sizeof ci_cache[i].from, "%s", from);
  snprintf(ci_cache[i].to, sizeof ci_cache[i].to, "%s", to);
}

static int os_resolve_ci(const char *path, char *out, size_t cap) {
  if (ci_cache_get(path, out, cap)) return 1;
  char work[1024];
  char built[1024];
  char *p;
  size_t bl = 0;
  snprintf(work, sizeof work, "%s", path);
  built[0] = 0;
  if (strchr(work, ':') || (strlen(work) > 1 && work[1] == ':')) return 0;
  p = work;
  if (*p == '/') { built[bl++] = '/'; built[bl] = 0; p++; }
  while (*p) {
    char comp[256], real[256];
    size_t cl = 0;
    while (*p && *p != '/' && cl + 1 < sizeof comp) comp[cl++] = *p++;
    comp[cl] = 0;
    if (*p == '/') p++;
    if (!cl) continue;
    if (ci_match(built[0] ? built : ".", comp, real, sizeof real)) {
      size_t rl = strlen(real);
      if (bl + rl + 2 >= sizeof built) return 0;
      if (bl && built[bl - 1] != '/') built[bl++] = '/';
      memcpy(built + bl, real, rl + 1);
      bl += rl;
    } else {
      size_t rl = cl;
      if (bl + rl + 2 >= sizeof built) return 0;
      if (bl && built[bl - 1] != '/') built[bl++] = '/';
      memcpy(built + bl, comp, rl + 1);
      bl += rl;
    }
  }
  if (!built[0]) return 0;
  snprintf(out, cap, "%s", built);
  ci_cache_put(path, out);
  return 1;
}

int os_open(const char *path, unsigned flags, os_file *out) {
  int fl;
  if ((flags & OS_READ) && (flags & OS_WRITE)) fl = O_RDWR;
  else if (flags & OS_WRITE) fl = O_WRONLY;
  else fl = O_RDONLY;
  if (flags & OS_CREATE) fl |= O_CREAT;
  if (flags & OS_TRUNC) fl |= O_TRUNC;
  if (flags & OS_EXCL) fl |= O_EXCL;
  if (flags & OS_APPEND) fl |= O_APPEND;
  int fd = open(path, fl, 0644);
  if (fd < 0 && !(flags & OS_CREATE)) {
    char fixed[1024];
    if (os_resolve_ci(path, fixed, sizeof fixed) && strcmp(fixed, path) != 0)
      fd = open(fixed, fl, 0644);
  }
  if (fd < 0) return -1;
  out->h = (intptr_t)fd;
  return 0;
}
int os_last_native_error(void) { return errno; }
int os_close(os_file *f) {
  if (f->h < 0) return -1;
  int r = close((int)f->h);
  f->h = -1;
  return r == 0 ? 0 : -1;
}
int os_read(os_file *f, void *buf, uint32_t n, uint32_t *got) {
  ssize_t r = read((int)f->h, buf, n);
  if (got) *got = r < 0 ? 0u : (uint32_t)r;
  return r < 0 ? -1 : 0;
}
int os_write(os_file *f, const void *buf, uint32_t n, uint32_t *wrote) {
  ssize_t r = write((int)f->h, buf, n);
  if (wrote) *wrote = r < 0 ? 0u : (uint32_t)r;
  return r < 0 ? -1 : 0;
}
int64_t os_seek(os_file *f, int64_t off, int whence) {
  int wh = whence == OS_SEEK_SET ? SEEK_SET
         : whence == OS_SEEK_END ? SEEK_END : SEEK_CUR;
  return (int64_t)lseek((int)f->h, (off_t)off, wh);
}
int64_t os_size(os_file *f) {
  struct stat st;
  if (fstat((int)f->h, &st) != 0) return -1;
  return (int64_t)st.st_size;
}
int os_truncate(os_file *f, int64_t size) {
  return ftruncate((int)f->h, (off_t)size) == 0 ? 0 : -1;
}
int os_flush(os_file *f) { return fsync((int)f->h) == 0 ? 0 : -1; }
int os_delete(const char *path) { return unlink(path) == 0 ? 0 : -1; }
/* declared here rather than including <stdio.h> (freestanding build) */
int rename(const char *from, const char *to);
int os_rename(const char *from, const char *to) {
  return rename(from, to) == 0 ? 0 : -1;
}
int os_stat_path(const char *path, os_stat_t *st) {
  struct stat s;
  if (stat(path, &s) != 0) {
    /* Windows paths are case-insensitive, Android's filesystem is not: the
     * engine asks for "Sbz1/FONTS/CLAIRVAUX.XFC" while the shipped file is
     * "Sbz1/Fonts/Clairvaux.xfc".  open() already fell back to the
     * component-by-component resolver; stat() did not, so GetFileAttributesA
     * reported ERROR_FILE_NOT_FOUND and the engine retried it every frame
     * (18 456 probes in one 60 s run, with a black screen). */
    char fixed[1024];
    if (!os_resolve_ci(path, fixed, sizeof fixed) || strcmp(fixed, path) == 0 ||
        stat(fixed, &s) != 0)
      return -1;
  }
  st->attr_dir = S_ISDIR(s.st_mode) ? 1u : 0u;
  st->size = (uint64_t)s.st_size;
  st->mtime_100ns = ((uint64_t)s.st_mtime + 11644473600ULL) * 10000000ULL;
  return 0;
}
int os_mkdir(const char *path) { return mkdir(path, 0755) == 0 ? 0 : -1; }
int os_rmdir(const char *path) { return rmdir(path) == 0 ? 0 : -1; }
int os_mkdir_p(const char *path) {
  char tmp[WIN32_PATH];
  unsigned n = win32_strlcpy(tmp, path, sizeof tmp);
  if (n == 0 || n >= sizeof tmp) return -1;
  for (unsigned i = 1; i < n; i++) {
    if (tmp[i] != '/') continue;
    char save = tmp[i];
    tmp[i] = 0;
    if (tmp[0]) mkdir(tmp, 0755);
    tmp[i] = save;
  }
  if (mkdir(tmp, 0755) == 0) return 0;
  return errno == EEXIST ? 0 : -1;
}
typedef struct { DIR *d; char path[WIN32_PATH]; } os_dir_posix;
void *os_opendir(const char *path) {
  os_dir_posix *p = (os_dir_posix *)os_alloc_native(sizeof(os_dir_posix), 1);
  if (!p) return 0;
  p->d = opendir(path);
  if (!p->d) { os_free_native(p); return 0; }
  win32_strlcpy(p->path, path, sizeof p->path);
  return p;
}
int os_readdir(void *d, char *name, unsigned cap, int *is_dir) {
  os_dir_posix *p = (os_dir_posix *)d;
  struct dirent *e;
  if (!p || !p->d) return 0;
  e = readdir(p->d);
  if (!e) return 0;
  win32_strlcpy(name, e->d_name, cap);
  if (is_dir) {
    char child[WIN32_PATH];
    os_stat_t st;
    unsigned n = win32_strlcpy(child, p->path, sizeof child);
    if (n + 1 < sizeof child) {
      if (n && child[n - 1] != '/') { child[n++] = '/'; child[n] = 0; }
      win32_strlcpy(child + n, e->d_name, sizeof child - n);
      *is_dir = (os_stat_path(child, &st) == 0 && st.attr_dir) ? 1 : 0;
    } else {
      *is_dir = 0;
    }
  }
  return 1;
}
void os_closedir(void *d) {
  os_dir_posix *p = (os_dir_posix *)d;
  if (!p) return;
  if (p->d) closedir(p->d);
  os_free_native(p);
}
void os_sleep_ms(unsigned ms) {
  struct timespec ts;
  if (!ms) ms = 1;
  ts.tv_sec = (long)(ms / 1000u);
  ts.tv_nsec = (long)(ms % 1000u) * 1000000L;
  nanosleep(&ts, 0);
}
uint64_t os_tick_ms(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)ts.tv_nsec / 1000000ULL;
}
uint64_t os_perf_counter(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}
uint64_t os_perf_freq(void) { return 1000000000ULL; }
uint64_t os_utc_filetime(void) {
  struct timespec ts;
  clock_gettime(CLOCK_REALTIME, &ts);
  return ((uint64_t)ts.tv_sec + 11644473600ULL) * 10000000ULL +
         (uint64_t)ts.tv_nsec / 100ULL;
}
unsigned os_thread_self_id(void) {
  return (unsigned)((uintptr_t)pthread_self() >> 3);
}
unsigned os_random_seed(void) { return (unsigned)os_tick_ms(); }
void srec_os_write(const char *s, unsigned n);   /* platform sink (logcat on Android) */
void os_write_stdout(const char *s, unsigned n) {
  /* fds 1/2 are /dev/null on Android: use the platform sink */
  srec_os_write(s, n);
}
void os_write_stderr(const char *s, unsigned n) {
  /* fds 1/2 are /dev/null on Android: use the platform sink */
  srec_os_write(s, n);
}
void os_exit(int code) { _exit(code); for (;;) { } }

static unsigned char g_native_arena[256u * 1024u];
static unsigned g_native_used;
void *os_alloc_native(unsigned n, int zero) {
  unsigned n2 = (n + 15u) & ~15u;
  if (g_native_used + n2 > sizeof g_native_arena) return 0;
  void *p = g_native_arena + g_native_used;
  g_native_used += n2;
  if (zero) memset(p, 0, n2);
  return p;
}
void os_free_native(void *p) { (void)p; }

#define OS_MAX_THREADS 48
typedef struct {
  volatile int used;
  intptr_t h;
  volatile int done;
  volatile int joined;
} os_thread_slot;
static os_thread_slot g_slots[OS_MAX_THREADS];
static os_lock g_slot_lock;
typedef struct { void (*fn)(void *); void *arg; int slot; } os_thread_start_t;
static os_thread_start_t g_starts[OS_MAX_THREADS];

static void *os_thread_tramp(void *p) {
  os_thread_start_t *s = (os_thread_start_t *)p;
  s->fn(s->arg);
  g_slots[s->slot].done = 1;
  return 0;
}
int os_thread_start(void (*fn)(void *), void *arg, int prio) {
  os_lock_enter(&g_slot_lock, OS_INFINITE);
  int slot = -1;
  for (int i = 0; i < OS_MAX_THREADS; i++)
    if (!g_slots[i].used) { slot = i; break; }
  if (slot < 0) { os_lock_leave(&g_slot_lock); return -1; }
  g_slots[slot].used = 1;
  g_slots[slot].done = 0;
  g_slots[slot].joined = 0;
  g_starts[slot].fn = fn;
  g_starts[slot].arg = arg;
  g_starts[slot].slot = slot;
  pthread_t th;
  pthread_attr_t attr;
  pthread_attr_init(&attr);
  pthread_attr_setstacksize(&attr, 2u * 1024u * 1024u);
  pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_JOINABLE);
  int rc = pthread_create(&th, &attr, os_thread_tramp, &g_starts[slot]);
  pthread_attr_destroy(&attr);
  if (rc != 0) { g_slots[slot].used = 0; os_lock_leave(&g_slot_lock); return -1; }
  g_slots[slot].h = (intptr_t)th;
  os_lock_leave(&g_slot_lock);
  (void)prio;
  return slot;
}
int os_thread_wait(int slot, unsigned timeout_ms) {
  os_thread_slot *s;
  if (slot < 0 || slot >= OS_MAX_THREADS) return 1;
  s = &g_slots[slot];
  if (!s->used) return 1;
  if (s->done) {
    if (timeout_ms == OS_INFINITE && !s->joined) {
      pthread_join((pthread_t)s->h, 0);
      s->joined = 1;
    }
    return 0;
  }
  if (timeout_ms == OS_INFINITE) {
    if (!s->joined) {
      pthread_join((pthread_t)s->h, 0);
      s->joined = 1;
    }
    s->done = 1;
    return 0;
  }
  uint64_t start = os_tick_ms();
  while (!s->done) {
    if (os_tick_ms() - start >= timeout_ms) return 1;
    os_sleep_ms(1);
  }
  return 0;
}
int os_thread_set_prio(int slot, int prio) {
  (void)slot; (void)prio; return 0;
}
void os_thread_leave(void) { pthread_exit(0); }
int os_thread_release(int slot) {
  os_thread_slot *s;
  if (slot < 0 || slot >= OS_MAX_THREADS) return -1;
  os_lock_enter(&g_slot_lock, OS_INFINITE);
  s = &g_slots[slot];
  if (s->used) {
    if (!s->joined) {
      if (s->done) pthread_join((pthread_t)s->h, 0);
      else pthread_detach((pthread_t)s->h);
      s->joined = 1;
    }
    s->used = 0;
  }
  os_lock_leave(&g_slot_lock);
  return 0;
}

void os_lock_init(os_lock *l) { l->state = 0; l->owner = 0; l->depth = 0; }
int os_lock_enter(os_lock *l, unsigned timeout_ms) {
  unsigned self = os_thread_self_id();
  if (l->owner == (int32_t)self && l->depth > 0) { l->depth++; return 0; }
  uint64_t start = os_tick_ms();
  for (;;) {
    int32_t expect = 0;
    if (__atomic_compare_exchange_n(&l->state, &expect, 1, 0,
                                    __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
      l->owner = (int32_t)self;
      l->depth = 1;
      return 0;
    }
    if (timeout_ms != OS_INFINITE && os_tick_ms() - start >= timeout_ms)
      return 1;
    os_sleep_ms(1);
  }
}
void os_lock_leave(os_lock *l) {
  if (l->depth > 1) { l->depth--; return; }
  l->depth = 0;
  l->owner = 0;
  __atomic_store_n(&l->state, 0, __ATOMIC_RELEASE);
}
void os_lock_destroy(os_lock *l) { (void)l; }

static __thread os_thread_data t_tdata;
os_thread_data *os_tlsdata(void) {
  if (!t_tdata.tid) t_tdata.tid = os_thread_self_id();
  return &t_tdata;
}

#endif /* _WIN32 */

/* ====================================================================== */
/* Both halves                                                           */
/* ====================================================================== */
void os_port_init(void) {
  os_lock_init(&g_slot_lock);
  os_tlsdata();
}
