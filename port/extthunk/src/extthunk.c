/* extthunk.c -- run-time guest thunk allocator.  See include/extthunk.h for the
 * contract and README.md for the dispatcher patch that makes it live.
 *
 * Design notes
 * ------------
 * 1. No guest machine code is generated and no per-thunk bytes are written into
 *    guest memory.  A thunk *is* an address in a reserved range; the patched
 *    dispatcher routes it to the registered C function.  This is the "extend the
 *    dispatcher's thunk concept" variant requested in the task and it has three
 *    properties the trampoline-bytes variant does not:
 *      - it cannot desynchronise from the host ABI (no hand-written stubs),
 *      - it needs no instruction cache maintenance on ARM,
 *      - a guest that reads the bytes at a thunk address sees zeros, which is
 *        harmless because the only thing the guest does with such an address is
 *        `call [eax]` (RndrGL.dll stores and calls the pointer, it never
 *        decodes it -- see the disassembly evidence in README.md).
 *
 * 2. The metadata table is host-resident.  Putting the {name, fn} array in guest
 *    memory would leak native pointers into the guest address space for no gain:
 *    no guest code looks inside the arena.
 *
 * 3. Concurrency: registration happens once at start-up on one thread; lookup
 *    (and the dispatcher's range test) happens at call time on any thread.  A
 *    slot is published store-ordered: fn, then name, then `ready` with release
 *    semantics; readers acquire-load `ready` before reading fn/name.  The slot
 *    index comes from an atomic fetch-add, so two registrations can never share
 *    a slot.  Nothing takes a lock, so a guest call never blocks on
 *    registration.
 *
 * 4. Bounds: arena addresses are not guest accesses by themselves (nothing is
 *    read or written there), so they are only range-checked.  Every real guest
 *    access in this file (argument fetch, return pop, string copy, bump
 *    allocation) is validated against cpu->mem_size first.
 */
#include "extthunk.h"

/* The port's libc subset: the recompiled runtime builds either with port/win32
 * (which declares these itself, see win32_internal.h) or with port/srec's mini
 * runtime.  Declared here so this file needs no <string.h>. */
void *memcpy(void *dst, const void *src, size_t n);
void *memset(void *dst, int c, size_t n);

/* ---------------------------------------------------------------------- */
/* Atomically published slot table                                        */
/* ---------------------------------------------------------------------- */
/* <stdatomic.h> is not usable in the port's freestanding Windows-on-x86_64
 * build (the clang builtin header pulls in <sys/cdefs.h>, which only exists in
 * a sysroot), so the compiler's __atomic builtins are used directly: they need
 * no header at all, they are what <stdatomic.h> expands to, and they are
 * available in every configuration this port builds (NDK clang, host clang). */
#if defined(__clang__) || defined(__GNUC__)
typedef unsigned ext_atomic_u;
typedef int ext_atomic_i;
#define EXT_LOAD_ACQ(p) __atomic_load_n((p), __ATOMIC_ACQUIRE)
#define EXT_STORE_REL(p, v) __atomic_store_n((p), (v), __ATOMIC_RELEASE)
#define EXT_CAS_WEAK(p, expected, desired) \
  __atomic_compare_exchange_n((p), (expected), (desired), 1, \
                              __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)
#else
/* No atomic builtins: registration is a start-up activity in practice, so a
 * plain volatile fallback keeps this compiling (single-threaded publishers). */
typedef volatile unsigned ext_atomic_u;
typedef volatile int ext_atomic_i;
#define EXT_LOAD_ACQ(p) (*(p))
#define EXT_STORE_REL(p, v) do { *(p) = (v); } while (0)
#define EXT_CAS_WEAK(p, expected, desired) \
  ((*(p) == *(expected)) ? (*(p) = (desired), 1) : (*(expected) = *(p), 0))
#endif

typedef struct ext_slot {
  char name[EXTTHUNK_NAME_MAX];
  fn_t fn;
  ext_atomic_i ready;          /* written last: publishes name and fn */
} ext_slot;

static ext_slot g_slots[EXTTHUNK_MAX_SLOTS];
static ext_atomic_u g_used = 0;          /* slots ever allocated              */
static ext_atomic_i g_warned_patch = 0;
static ext_atomic_i g_warned_short = 0;

/* Arena (trampolines). */
static uint32_t g_base = EXTTHUNK_DEFAULT_BASE;
static uint32_t g_bytes = EXTTHUNK_DEFAULT_BYTES;
static uint32_t g_cap;                   /* slots, 0 until derived            */

/* Arena (permanent guest data). */
static uint32_t g_data_base = EXTTHUNK_DATA_DEFAULT_BASE;
static uint32_t g_data_bytes = EXTTHUNK_DATA_DEFAULT_BYTES;
static uint32_t g_data_used;

static void (*g_log)(const char *msg, void *user);
static void *g_log_user;

/* ---------------------------------------------------------------------- */
/* Tiny logging (a freestanding runtime has no printf)                     */
/* ---------------------------------------------------------------------- */
static void ext_log(const char *msg) {
  if (g_log) g_log(msg, g_log_user);
}

static void ext_log_num(const char *prefix, uint32_t value, int hex,
                        const char *suffix) {
  char buf[112];
  char num[12];
  unsigned n = 0, k = 0;
  static const char digits[] = "0123456789ABCDEF";
  if (!prefix) prefix = "";
  if (!suffix) suffix = "";
  for (const char *p = prefix; *p && n < sizeof buf - 20; p++) buf[n++] = *p;
  if (hex) {
    buf[n++] = '0';
    buf[n++] = 'x';
    for (int shift = 28; shift >= 0; shift -= 4)
      buf[n++] = digits[(value >> shift) & 0xFu];
  } else {
    if (value == 0) num[k++] = '0';
    while (value && k < sizeof num) { num[k++] = (char)('0' + value % 10u); value /= 10u; }
    while (k) buf[n++] = num[--k];
  }
  for (const char *p = suffix; *p && n < sizeof buf - 1; p++) buf[n++] = *p;
  buf[n] = 0;
  ext_log(buf);
}

void extthunk_set_log(void (*fn)(const char *msg, void *user), void *user) {
  g_log = fn;
  g_log_user = user;
}

/* ---------------------------------------------------------------------- */
/* Small string helpers (no strcmp/strlen from the CRT)                   */
/* ---------------------------------------------------------------------- */
static int ext_streq(const char *a, const char *b) {
  if (!a || !b) return 0;
  while (*a && *a == *b) { a++; b++; }
  return *a == *b;
}

/* Copy at most cap-1 bytes and NUL-terminate; returns the source length, or -1
 * when the source does not fit (nothing is left half-written). */
static int ext_strcpy_n(char *dst, const char *src, unsigned cap) {
  unsigned n = 0;
  if (!dst || !src || cap == 0) return -1;
  while (src[n]) {
    if (n + 1 >= cap) { dst[0] = 0; return -1; }
    dst[n] = src[n];
    n++;
  }
  dst[n] = 0;
  return (int)n;
}

/* ---------------------------------------------------------------------- */
/* Dispatcher hooks                                                       */
/* ---------------------------------------------------------------------- */
#ifdef SREC_EXT_THUNK_HOOKS
int extthunk_hooks_installed(void) { return 1; }

int extthunk_install_hooks(void) {
  /* The two variables live in srec_core.c (see the patch in README.md).  They
   * are NULL until an extthunk_*() call installs them, which is why the
   * dispatcher keeps working unchanged when this layer is not linked. */
  srec_ext_is_thunk = extthunk_is_thunk;
  srec_ext_invoke_thunk = extthunk_invoke;
  return 1;
}
#else
int extthunk_hooks_installed(void) { return 0; }

int extthunk_install_hooks(void) {
  /* srec.h was not patched: there are no hook variables to assign, so nothing a
   * registered address could ever reach.  Say so loudly once and let
   * extthunk_register() return 0 instead of handing out dead addresses. */
  int expected = 0;
  if (EXT_CAS_WEAK(&g_warned_patch, &expected, 1))
    ext_log("extthunk: srec.h is not patched (SREC_EXT_THUNK_HOOKS undefined);"
            " runtime thunks disabled -- apply the port/extthunk README hunks");
  return 0;
}
#endif

/* ---------------------------------------------------------------------- */
/* Arena                                                                  */
/* ---------------------------------------------------------------------- */
static uint32_t ext_capacity_for(uint32_t bytes) {
  uint32_t slots = bytes / EXTTHUNK_STRIDE;
  if (slots > EXTTHUNK_MAX_SLOTS) slots = EXTTHUNK_MAX_SLOTS;
  return slots;
}

/* Derive the slot count for the default arena when nobody called set_arena. */
static void ext_ensure_arena(void) {
  if (g_cap == 0) g_cap = ext_capacity_for(g_bytes);
}

void extthunk_set_arena(uint32_t base, uint32_t bytes) {
  (void)extthunk_install_hooks();
  if (EXT_LOAD_ACQ(&g_used) != 0) {
    ext_log("extthunk: set_arena ignored (thunks already registered)");
    return;
  }
  if (base == 0 || bytes < EXTTHUNK_STRIDE) {
    ext_log("extthunk: set_arena needs base != 0 and bytes >= 16");
    return;
  }
  if (bytes / EXTTHUNK_STRIDE > 0xFFFFFFFFu - base) {
    ext_log("extthunk: set_arena range wraps the 32-bit guest space");
    return;
  }
  g_base = base;
  g_bytes = bytes;
  g_cap = ext_capacity_for(bytes);
}

uint32_t extthunk_base(void) { ext_ensure_arena(); return g_base; }
uint32_t extthunk_end(void) { return extthunk_base() + extthunk_capacity() * EXTTHUNK_STRIDE; }
uint32_t extthunk_capacity(void) { ext_ensure_arena(); return g_cap; }
uint32_t extthunk_count(void) { return EXT_LOAD_ACQ(&g_used); }

void extthunk_set_data_arena(uint32_t base, uint32_t bytes) {
  if (g_data_used != 0) {
    ext_log("extthunk: set_data_arena ignored (data already allocated)");
    return;
  }
  if (base == 0 || bytes == 0 || base + bytes < base) {
    ext_log("extthunk: set_data_arena needs base != 0 and a non-wrapping size");
    return;
  }
  g_data_base = base;
  g_data_bytes = bytes;
}

int extthunk_arena_overlaps(uint32_t lo, uint32_t hi) {
  uint32_t b, e;
  if (lo >= hi) return 0;
  b = g_base;
  e = b + extthunk_capacity() * EXTTHUNK_STRIDE;
  if (b < hi && lo < e) return 1;
  b = g_data_base;
  e = b + g_data_bytes;
  if (b < hi && lo < e) return 1;
  return 0;
}

/* ---------------------------------------------------------------------- */
/* Registration                                                           */
/* ---------------------------------------------------------------------- */
uint32_t extthunk_register(const char *name, void (*fn)(cpu_t *cpu)) {
  char copy[EXTTHUNK_NAME_MAX];
  uint32_t idx, used;

  if (!name || !name[0] || !fn) return 0;
  if (!extthunk_install_hooks()) return 0;        /* no dispatcher support */
  ext_ensure_arena();
  if (g_cap == 0) return 0;

  /* Validate the name before claiming a slot so a bad name cannot burn one. */
  if (ext_strcpy_n(copy, name, EXTTHUNK_NAME_MAX) < 0) {
    int expected = 0;
    if (EXT_CAS_WEAK(&g_warned_short, &expected, 1))
      ext_log("extthunk: entry-point name longer than 47 characters, refused");
    return 0;
  }

  /* Idempotent: the same name always maps to the same address, so a renderer
   * that asks twice (or two layers that agree on a name) cannot get two
   * different pointers for one entry point. */
  used = EXT_LOAD_ACQ(&g_used);
  if (used > g_cap) used = g_cap;
  for (idx = 0; idx < used; idx++) {
    if (EXT_LOAD_ACQ(&g_slots[idx].ready) &&
        ext_streq(g_slots[idx].name, copy)) {
      if (g_slots[idx].fn != fn)
        ext_log("extthunk: duplicate name registered with a different function");
      return g_base + idx * EXTTHUNK_STRIDE;
    }
  }

  /* Claim a slot only if one is really free: a failed registration must not
   * consume capacity (the overflow test relies on that). */
  for (;;) {
    unsigned cur = EXT_LOAD_ACQ(&g_used);
    if (cur >= g_cap) {
      ext_log_num("extthunk: arena exhausted at ", cur, 0, " thunks");
      return 0;
    }
    if (EXT_CAS_WEAK(&g_used, &cur, cur + 1u)) { idx = cur; break; }
    /* `cur` was reloaded by the failed CAS: retry */
  }

  /* Publish: function first, then the name, then `ready` (release).  A reader
   * that observes ready == 1 is guaranteed to observe both. */
  g_slots[idx].fn = fn;
  ext_strcpy_n(g_slots[idx].name, copy, EXTTHUNK_NAME_MAX);
  EXT_STORE_REL(&g_slots[idx].ready, 1);

  return g_base + idx * EXTTHUNK_STRIDE;
}

/* Slot index for a guest address, or EXTTHUNK_MAX_SLOTS when `pc` is not a
 * live thunk. */
static uint32_t ext_slot_of(uint32_t pc) {
  uint32_t b, off, used;
  ext_ensure_arena();
  b = g_base;
  if (pc < b) return EXTTHUNK_MAX_SLOTS;
  off = pc - b;
  if (off % EXTTHUNK_STRIDE) return EXTTHUNK_MAX_SLOTS;
  off /= EXTTHUNK_STRIDE;
  used = EXT_LOAD_ACQ(&g_used);
  if (off >= g_cap || off >= used) return EXTTHUNK_MAX_SLOTS;
  if (!EXT_LOAD_ACQ(&g_slots[off].ready)) return EXTTHUNK_MAX_SLOTS;
  return off;
}

int extthunk_is_thunk(uint32_t pc) { return ext_slot_of(pc) < EXTTHUNK_MAX_SLOTS; }

void extthunk_invoke(cpu_t *cpu, uint32_t pc) {
  uint32_t slot = ext_slot_of(pc);
  if (slot >= EXTTHUNK_MAX_SLOTS) return;
  g_slots[slot].fn(cpu);
}

uint32_t extthunk_lookup(const char *name) {
  uint32_t idx, used;
  if (!name || !name[0]) return 0;
  used = EXT_LOAD_ACQ(&g_used);
  if (used > g_cap) used = g_cap;
  for (idx = 0; idx < used; idx++) {
    if (!EXT_LOAD_ACQ(&g_slots[idx].ready)) continue;
    if (ext_streq(g_slots[idx].name, name)) return g_base + idx * EXTTHUNK_STRIDE;
  }
  return 0;
}

fn_t extthunk_fn(uint32_t addr) {
  uint32_t slot = ext_slot_of(addr);
  return slot < EXTTHUNK_MAX_SLOTS ? g_slots[slot].fn : (fn_t)0;
}

const char *extthunk_name(uint32_t addr) {
  uint32_t slot = ext_slot_of(addr);
  return slot < EXTTHUNK_MAX_SLOTS ? g_slots[slot].name : (const char *)0;
}

void extthunk_reset(void) {
  uint32_t idx;
  for (idx = 0; idx < EXTTHUNK_MAX_SLOTS; idx++) {
    EXT_STORE_REL(&g_slots[idx].ready, 0);
    g_slots[idx].fn = (fn_t)0;
    g_slots[idx].name[0] = 0;
  }
  EXT_STORE_REL(&g_used, 0u);
  g_data_used = 0;
  EXT_STORE_REL(&g_warned_patch, 0);
  EXT_STORE_REL(&g_warned_short, 0);
}

/* ---------------------------------------------------------------------- */
/* Guest memory (every access bounds-checked against cpu->mem_size)        */
/* ---------------------------------------------------------------------- */
int extthunk_guest_range(cpu_t *cpu, uint32_t addr, uint32_t bytes) {
  if (!cpu || !cpu->mem) return 0;
  if (addr > cpu->mem_size) return 0;
  return bytes <= cpu->mem_size - addr;
}

uint32_t extthunk_guest_load32(cpu_t *cpu, uint32_t addr) {
  uint32_t v = 0;
  if (extthunk_guest_range(cpu, addr, 4)) memcpy(&v, cpu->mem + addr, 4);
  return v;
}

int32_t extthunk_guest_load_i32(cpu_t *cpu, uint32_t addr) {
  return (int32_t)extthunk_guest_load32(cpu, addr);
}

void extthunk_guest_store32(cpu_t *cpu, uint32_t addr, uint32_t v) {
  if (extthunk_guest_range(cpu, addr, 4)) memcpy(cpu->mem + addr, &v, 4);
}

uint8_t extthunk_guest_load8(cpu_t *cpu, uint32_t addr) {
  if (!extthunk_guest_range(cpu, addr, 1)) return 0;
  return cpu->mem[addr];
}

uint32_t extthunk_guest_string(cpu_t *cpu, uint32_t addr, char *dst,
                               uint32_t cap) {
  uint32_t i = 0;
  if (!dst || cap == 0) return 0;
  while (i + 1 < cap) {
    char c;
    if (!extthunk_guest_range(cpu, addr + i, 1)) { dst[0] = 0; return 0; }
    c = (char)cpu->mem[addr + i];
    dst[i] = c;
    if (!c) return i;
    i++;
  }
  dst[i] = 0;
  return i;
}

uint32_t extthunk_guest_alloc(cpu_t *cpu, uint32_t bytes, uint32_t align) {
  uint32_t addr, end, arena_end;
  if (!cpu || !cpu->mem || bytes == 0) return 0;
  if (align == 0) align = 4;
  if (align & (align - 1u)) return 0;             /* power of two only */
  if (g_data_used > g_data_bytes) return 0;
  addr = g_data_base + g_data_used;
  if (addr + (align - 1u) < addr) return 0;
  addr = (addr + (align - 1u)) & ~(align - 1u);
  if (addr + bytes < addr) return 0;
  end = addr + bytes;
  arena_end = g_data_base + g_data_bytes;
  if (arena_end < g_data_base || end > arena_end) {
    ext_log("extthunk: data arena exhausted");
    return 0;
  }
  if (end > cpu->mem_size) {
    ext_log_num("extthunk: data arena lies above guest memory at ", end, 1, 0);
    return 0;
  }
  memset(cpu->mem + addr, 0, bytes);
  g_data_used = end - g_data_base;
  return addr;
}

uint32_t extthunk_guest_put(cpu_t *cpu, const void *src, uint32_t bytes,
                            uint32_t align) {
  uint32_t addr;
  if (!src || bytes == 0) return 0;
  addr = extthunk_guest_alloc(cpu, bytes + 1u, align);   /* room for a NUL */
  if (!addr) return 0;
  memcpy(cpu->mem + addr, src, bytes);
  cpu->mem[addr + bytes] = 0;
  return addr;
}

/* ---------------------------------------------------------------------- */
/* stdcall frame helpers                                                  */
/* ---------------------------------------------------------------------- */
uint32_t extthunk_arg(cpu_t *cpu, unsigned index) {
  uint32_t addr;
  if (!cpu) return 0;
  addr = cpu->esp + 4u + 4u * (uint32_t)index;
  if (addr < cpu->esp) return 0;                 /* 32-bit wrap */
  return extthunk_guest_load32(cpu, addr);
}

void extthunk_stdcall_ret(cpu_t *cpu, unsigned nargs) {
  uint32_t ret;
  if (!cpu) return;
  ret = extthunk_guest_load32(cpu, cpu->esp);
  cpu->esp += 4u + 4u * (uint32_t)nargs;
  cpu->pc = ret;
}

void extthunk_stdcall_ret_val(cpu_t *cpu, unsigned nargs, uint32_t value) {
  if (!cpu) return;
  cpu->eax = value;
  extthunk_stdcall_ret(cpu, nargs);
}
