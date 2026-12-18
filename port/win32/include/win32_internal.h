/* win32_internal.h -- internals shared by the shim's translation units.
 *
 * Not part of the public porting surface (that is include/win32.h).  This
 * header pulls in the recompiler CPU record and defines the plumbing every
 * stub uses: guest-memory access, the stdcall argument/return macros, the
 * handle table, the guest heap arena, path mapping, the OS layer and logging.
 */
#ifndef WIN32_INTERNAL_H
#define WIN32_INTERNAL_H

#include <stdint.h>
#include <stddef.h>
#include <stdarg.h>

#include "win32.h"
#include "srec.h"     /* cpu_t, guest memory; -I port/srec/runtime */

/* ---------------------------------------------------------------------- */
/* The four libc functions the shim needs.  Declared here (never via       */
/* <string.h>) so the freestanding Windows build needs no CRT headers;     */
/* os_port.c supplies definitions for the host test build, and Android     */
/* satisfies them from bionic / the srec mini runtime.                     */
/* ---------------------------------------------------------------------- */
void *memcpy(void *dst, const void *src, size_t n);
void *memmove(void *dst, const void *src, size_t n);
void *memset(void *dst, int c, size_t n);
int memcmp(const void *a, const void *b, size_t n);
size_t strlen(const char *s);
int strcmp(const char *a, const char *b);
int strncmp(const char *a, const char *b, size_t n);
char *strncpy(char *d, const char *s, size_t n);
char *strcpy(char *d, const char *s);

/* ====================================================================== */
/* Guest memory                                                           */
/* ====================================================================== */
static inline int g_range(cpu_t *c, uint32_t a, uint32_t n) {
  return a <= c->mem_size && n <= (uint32_t)(c->mem_size - a);
}
static inline void *g_ptr(cpu_t *c, uint32_t a) {
  return g_range(c, a, 1) ? (void *)(c->mem + a) : (void *)0;
}
static inline uint32_t g_ld32(cpu_t *c, uint32_t a) {
  uint32_t v = 0;
  if (g_range(c, a, 4)) memcpy(&v, c->mem + a, 4);
  return v;
}
static inline void g_st32(cpu_t *c, uint32_t a, uint32_t v) {
  if (g_range(c, a, 4)) memcpy(c->mem + a, &v, 4);
}
static inline uint16_t g_ld16(cpu_t *c, uint32_t a) {
  uint16_t v = 0;
  if (g_range(c, a, 2)) memcpy(&v, c->mem + a, 2);
  return v;
}
static inline void g_st16(cpu_t *c, uint32_t a, uint16_t v) {
  if (g_range(c, a, 2)) memcpy(c->mem + a, &v, 2);
}
static inline uint8_t g_ld8(cpu_t *c, uint32_t a) {
  return g_range(c, a, 1) ? c->mem[a] : 0;
}
static inline void g_st8(cpu_t *c, uint32_t a, uint8_t v) {
  if (g_range(c, a, 1)) c->mem[a] = v;
}
/* Copy a NUL-terminated guest string into a native buffer. Returns strlen. */
unsigned g_strcpy_out(cpu_t *c, uint32_t addr, char *dst, unsigned cap);
/* Copy a native string into guest memory (always NUL terminated). */
void g_strcpy_in(cpu_t *c, char *dst_guest, unsigned cap, const char *src);
/* UTF-16LE guest string -> native UTF-32ish path buffer (BMP only). */
unsigned g_wstrcpy_out(cpu_t *c, uint32_t addr, WCHAR *dst, unsigned cap);

/* ====================================================================== */
/* stdcall plumbing                                                       */
/* ====================================================================== */
/* Usage:
 *     WIN_BEGIN(cpu);
 *     uint32_t a0 = WA(cpu, 0);
 *     WRET(cpu, 2, result);            or  WEND(cpu, 2);
 */
#define WIN_BEGIN(cpu) uint32_t win_sp_ = (cpu)->esp
#define WA(cpu, n) ((uint32_t)g_ld32((cpu), win_sp_ + 4u + 4u * (uint32_t)(n)))
#define WEND(cpu, n)                                                       \
  do {                                                                     \
    uint32_t ra_ = (uint32_t)g_ld32((cpu), win_sp_);                       \
    (cpu)->esp = win_sp_ + 4u + 4u * (uint32_t)(n);                        \
    (cpu)->pc = ra_;                                                       \
  } while (0)
#define WRET(cpu, n, v)                                                    \
  do {                                                                     \
    (cpu)->eax = (uint32_t)(v);                                            \
    WEND((cpu), (n));                                                      \
  } while (0)
/* cdecl: the *caller* pops the arguments, the stub only pops the return
 * address.  Used by the wsprintf family. */
#define WEND_CDECL(cpu)                                                    \
  do {                                                                     \
    uint32_t ra_ = (uint32_t)g_ld32((cpu), win_sp_);                       \
    (cpu)->esp = win_sp_ + 4u;                                             \
    (cpu)->pc = ra_;                                                       \
  } while (0)

/* ====================================================================== */
/* Logging / tracing                                                      */
/* ====================================================================== */
/* Minimal formatter: %s %c %d %i %u %x %X %p with optional width/zero pad,
 * l/ll/h size modifiers.  Returns the number of characters that fit. */
int win32_format(char *buf, unsigned cap, const char *fmt, ...);
int win32_vformat(char *buf, unsigned cap, const char *fmt, va_list ap);
extern int win32_exit_requested;
extern int win32_exit_code;

void win32_logf(const char *fmt, ...);       /* -> stderr / logcat / debug     */
void win32_trace(const char *dll, const char *fn, const char *fmt, ...);

/* Set by the port to 1 to log every unimplemented / stubbed entry point. */
extern int win32_trace_level;   /* 0 = quiet, 1 = stubs, 2 = every call */
/* SREC_SLEEP_REAL: 0 = Sleep() only advances the virtual clock (old
 * behaviour), 1 = also yield a bounded real slice, 2 = block for the
 * full requested time. */
extern int win32_sleep_real;

/* ====================================================================== */
/* Handle table                                                           */
/* ====================================================================== */
enum {
  HT_FREE = 0,
  HT_FILE,        /* value = os file slot                              */
  HT_CONSOLE,     /* value = 0 stdin, 1 stdout, 2 stderr               */
  HT_EVENT,
  HT_MUTEX,
  HT_THREAD,
  HT_PROCESS,
  HT_HEAP,
  HT_KEY,         /* value = registry key index                        */
  HT_MAPPING,     /* value = file mapping slot                         */
  HT_FIND,        /* value = find-state slot                           */
  HT_DISPLAY      /* value = window index (GetDC)                      */
};

#define WIN32_HANDLE_TYPE(h) ((unsigned)((h) >> 24))
#define WIN32_HANDLE_COUNT 512

typedef struct win32_handle {
  uint32_t type;
  int32_t value;
  uint32_t extra;
} win32_handle;

void win32_handle_init(void);
uint32_t win32_handle_alloc(uint32_t type, int32_t value, uint32_t extra);
win32_handle *win32_handle_get(uint32_t h, uint32_t type);
const win32_handle *win32_handle_getc(uint32_t h, uint32_t type);
int win32_handle_free(uint32_t h);            /* 1 on success */
uint32_t win32_handle_find(uint32_t type, int32_t value);

/* ====================================================================== */
/* Guest heap arena + VirtualAlloc regions                                */
/* ====================================================================== */
#define WIN32_MAX_HEAPS 16
#define WIN32_MAX_VA 96

typedef struct win32_heap {
  uint32_t base;      /* guest address of the arena                */
  uint32_t size;
  uint32_t first;     /* offset of the first block (0 = empty)     */
  uint32_t brk;       /* offset of the next never-used byte        */
  uint32_t tail;      /* offset of the last block (0 = empty)      */
  uint32_t first_free;/* head of the free-block list (0 = none)    */
  int32_t used;
  int32_t process_heap;
} win32_heap;

typedef struct win32_va {
  uint32_t base;
  uint32_t size;
  uint32_t protect;
  uint32_t state;     /* MEM_FREE / MEM_COMMIT / MEM_RESERVE       */
} win32_va;

void win32_heap_init(cpu_t *cpu, uint32_t heap_base, uint32_t heap_size);
uint32_t win32_heap_alloc(cpu_t *cpu, int32_t heap, uint32_t bytes, int zero);
uint32_t win32_heap_realloc(cpu_t *cpu, int32_t heap, uint32_t p, uint32_t bytes);
int win32_heap_free(cpu_t *cpu, int32_t heap, uint32_t p);
int win32_heap_size(cpu_t *cpu, int32_t heap, uint32_t p, uint32_t *size);
/* One census line per block of the loading-stall probe (see round_heap_probe). */
void win32_heap_report(const char *why);
uint32_t win32_va_alloc(cpu_t *cpu, uint32_t addr, uint32_t size,
                        uint32_t type, uint32_t protect);
int win32_va_free(cpu_t *cpu, uint32_t addr, uint32_t size, uint32_t type);
int win32_va_query(cpu_t *cpu, uint32_t addr, win32_va *out);
extern uint32_t win32_va_lo, win32_va_hi;   /* guest window for VirtualAlloc */

/* ====================================================================== */
/* Path mapping: guest Windows paths -> host paths                        */
/* ====================================================================== */
#define WIN32_PATH 512
/* Map "Sbz1\\GameData\\x.dat" (or "C:\\...") to a host path under the root.
 * Returns 1 on success. `out` receives a NUL-terminated host path. */
int win32_map_path(cpu_t *cpu, const char *guest_path, char *out, unsigned cap);
/* Same, but the guest path is at a guest address. */
int win32_map_path_g(cpu_t *cpu, uint32_t addr, char *out, unsigned cap);
/* Virtual current directory (guest, "Sbz1" style, "" = root). */
const char *win32_get_cwd(void);
int win32_set_cwd(const char *guest_path);
const char *win32_get_root(void);
void win32_init_paths(void);

/* ====================================================================== */
/* Registry hive (in-memory, persisted to <root>/win32_registry.txt)      */
/* ====================================================================== */
int  win32_reg_open(const char *path, int create, int32_t *out_key);
int  win32_reg_query(int32_t key, const char *value, uint32_t *type,
                     void *data, uint32_t *size);
int  win32_reg_set(int32_t key, const char *value, uint32_t type,
                   const void *data, uint32_t size);
int  win32_reg_delete_key(const char *path);
int  win32_reg_delete_value(int32_t key, const char *value);
int  win32_reg_enum_key(int32_t key, uint32_t index, char *name, uint32_t cap);
int  win32_reg_enum_value(int32_t key, uint32_t index, char *name, uint32_t cap,
                          uint32_t *type, void *data, uint32_t *size);
void win32_reg_flush(void);
void win32_reg_init(void);
void win32_reg_free(void);
/* Canonicalise a predefined HKEY plus a subkey into a hive path. */
int win32_reg_path(uint32_t hkey, const char *sub, char *out, unsigned cap);

/* ====================================================================== */
/* OS layer (src/os_port.c)                                               */
/* ====================================================================== */
#define OS_READ 1u
#define OS_WRITE 2u
#define OS_CREATE 4u
#define OS_TRUNC 8u
#define OS_APPEND 16u
#define OS_EXCL 32u
#define OS_SEEK_SET 0
#define OS_SEEK_CUR 1
#define OS_SEEK_END 2

typedef struct os_file { intptr_t h; } os_file;

typedef struct os_stat {
  uint32_t attr_dir;      /* 1 when the path is a directory */
  uint64_t size;
  uint64_t mtime_100ns;   /* Windows FILETIME units          */
} os_stat_t;

int  os_open(const char *path, unsigned flags, os_file *out);
int  os_last_native_error(void);   /* host errno / GetLastError of the last os_* call */
int  os_close(os_file *f);
int  os_read(os_file *f, void *buf, uint32_t n, uint32_t *got);
int  os_write(os_file *f, const void *buf, uint32_t n, uint32_t *wrote);
int64_t os_seek(os_file *f, int64_t off, int whence);
int64_t os_size(os_file *f);
int  os_truncate(os_file *f, int64_t size);
int  os_flush(os_file *f);
int  os_delete(const char *path);
int  os_rename(const char *from, const char *to);
int  os_stat_path(const char *path, os_stat_t *st);
int  os_mkdir(const char *path);
int  os_rmdir(const char *path);
int  os_mkdir_p(const char *path);
void *os_opendir(const char *path);
int  os_readdir(void *d, char *name, unsigned cap, int *is_dir);
void os_closedir(void *d);
void os_sleep_ms(unsigned ms);
uint64_t os_tick_ms(void);
uint64_t os_perf_counter(void);
uint64_t os_perf_freq(void);

/* Validate the guest heap arena (blocks, free list, bump/tail invariants).
 * Returns 1 = clean, 0 = corrupt, -1 = no cpu/memory yet.  Diagnostic. */
int win32_heap_validate_all(void *cpu, const char *why);
uint64_t os_utc_filetime(void);

int  os_thread_start(void (*fn)(void *), void *arg, int prio);
int  os_thread_wait(int slot, unsigned timeout_ms);   /* 0 ok, 1 timeout */
int  os_thread_set_prio(int slot, int prio);
int  os_thread_release(int slot);
void os_thread_leave(void);
unsigned os_thread_self_id(void);
void os_port_init(void);
void *os_alloc_native(unsigned n, int zero);   /* shim bookkeeping only */
void os_free_native(void *p);

typedef struct os_lock { volatile int32_t state; int32_t owner; int32_t depth; } os_lock;
void os_lock_init(os_lock *l);
int  os_lock_enter(os_lock *l, unsigned timeout_ms);  /* 0 = acquired */
void os_lock_leave(os_lock *l);
void os_lock_destroy(os_lock *l);

typedef struct os_thread_data {
  unsigned last_error;
  unsigned tid;
  int32_t thread_slot;
  void *tls[64];
} os_thread_data;
os_thread_data *os_tlsdata(void);

void os_write_stdout(const char *s, unsigned n);
void os_write_stderr(const char *s, unsigned n);
void os_exit(int code);
unsigned os_random_seed(void);

/* ====================================================================== */
/* user32 internals exposed to kernel32.c                                 */
/* ====================================================================== */
int win32_screen_metric(int index);
void win32_msg_quit(int code);
void win32_msg_pump(void);
const win32_display_ops *win32_display(void);
void *win32_display_user(void);
win32_guest_call_fn win32_get_guest_call(void);
void win32_ui_reset(void);
win32_thread_body_fn win32_get_thread_body(void);

/* ====================================================================== */
/* Small string helpers                                                   */
/* ====================================================================== */
unsigned win32_strlcpy(char *dst, const char *src, unsigned cap);
int win32_stricmp(const char *a, const char *b);
int win32_strnicmp(const char *a, const char *b, unsigned n);
char *win32_strchr(const char *s, int ch);
int win32_sprintf(char *buf, unsigned cap, const char *fmt, ...);

/* ---------------------------------------------------------------------- */
/* Global shim state (defined in kernel32.c)                              */
/* ---------------------------------------------------------------------- */
extern cpu_t *win32_cpu;
extern uint8_t *win32_mem;
extern uint32_t win32_mem_size;

#endif /* WIN32_INTERNAL_H */
