/* com_guest.c -- guest-side COM arena, vtables, object table and the IUnknown
 *                dispatch that every interface shares.
 *
 * See include/com_guest.h for the object layout and the "how to add an
 * interface" recipe, and README.md for the guest-COM design as a whole.
 *
 * Everything here is plain C11 with no CRT and no allocation outside
 * cpu->mem: the engine receives 32-bit guest addresses, so the objects and
 * their vtables have to *be* guest memory, not host memory that happens to
 * look similar.
 */
#include "win32_internal.h"
#include "com_guest.h"

/* The generated import table gives us the thunk window and the name -> thunk
 * mapping (SREC_THUNK_BASE + index*16).  It always exists in a port build; the
 * fallback below only keeps this translation unit compilable in isolation
 * (the layout is exactly the one gen_imports.py emits). */
#if defined(__has_include)
#  if __has_include("imports_gen.h")
#    include "imports_gen.h"
#    define COM_HAVE_IMPORTS_GEN 1
#  endif
#endif
#ifndef COM_HAVE_IMPORTS_GEN
typedef struct srec_import_desc {
  const char *name;
  uint16_t ordinal;
  uint16_t thunk;
} srec_import_desc;
typedef struct srec_import_table {
  const char *dll;
  const srec_import_desc *descs;
  unsigned count;
} srec_import_table;
extern const srec_import_table g_import_tables[];
extern const unsigned g_import_table_count;
#define SREC_THUNK_BASE 0x00E00000u
#define SREC_THUNK_STRIDE 16
#endif

/* The DLL name under which the synthetic COM imports are registered.  See
 * gen/com_imports.json. */
#define COM_IMPORT_DLL "com32"

/* ====================================================================== */
/* 1. State                                                               */
/* ====================================================================== */
static cpu_t *g_com_cpu;
static int g_initialised;
static uint32_t g_arena_base;
static uint32_t g_arena_size;
static uint32_t g_arena_brk;          /* bytes handed out so far */
/* ------------------------------------------------------------------ lock
 * The guest runs more than one thread (the engine starts a worker), and the arena,
 * the object table and the class table are shared host state.  Unsynchronised
 * read-modify-write on the arena break handed the same guest address to two objects,
 * whose vtables then overwrote each other.
 */
static volatile int g_com_lock;
static volatile int g_com_lock_owner;
static volatile int g_com_lock_depth;

static unsigned com_self_id(void) {
  /* the port's OS layer already provides a per-thread id; TLS is unavailable here */
  extern unsigned os_thread_self_id(void);
  return os_thread_self_id();
}

static void com_lock_acquire(void) {
  unsigned self = com_self_id();
  if (g_com_lock_owner == (int)self) { g_com_lock_depth++; return; }
  while (__sync_lock_test_and_set(&g_com_lock, 1)) {
    while (g_com_lock) { }
  }
  g_com_lock_owner = (int)self;
  g_com_lock_depth = 1;
}

static void com_lock_release(void) {
  if (g_com_lock_depth > 1) { g_com_lock_depth--; return; }
  g_com_lock_depth = 0;
  g_com_lock_owner = 0;
  __sync_lock_release(&g_com_lock);
}

static uint32_t g_free_obj;           /* guest addr of the first dead object */
static com_thunk_resolver g_resolver;

typedef struct com_class {
  const char *name;                   /* must outlive the object (literal) */
  uint32_t vtbl;                      /* guest address of the vtable      */
  const com_method *methods;
  int nmeth;
  void (*destroy)(cpu_t *cpu, com_object *o);
} com_class;

static com_class g_classes[COM_MAX_CLASSES];
static int g_nclasses;

typedef struct com_objrec {
  uint32_t addr;
  int32_t cls;
} com_objrec;

static com_objrec g_objects[COM_MAX_OBJECTS];

/* Live-object bookkeeping added for the level-load diagnosis: the load keeps
 * 133+ DirectSound buffers alive at once, so the 256-entry table was exhausted
 * and CreateSoundBuffer returned E_FAIL.  These two counters log the real
 * high-water requirement once per 256 objects instead of guessing a cap. */
static unsigned g_objects_live;
static unsigned g_objects_hwm;

/* Offset of the host-private state area inside a guest object. */
#define COM_STATE_OFS (16u + 8u)

/* ====================================================================== */
/* 2. Arena                                                               */
/* ====================================================================== */
static cpu_t *com_acquire_cpu(void) {
  if (!g_com_cpu) g_com_cpu = win32_cpu;
  if (!g_com_cpu) return 0;
  if (!g_initialised) com_guest_bind(g_com_cpu);
  return g_initialised ? g_com_cpu : 0;
}

void com_guest_bind(cpu_t *cpu) {
  if (!cpu || !cpu->mem || !cpu->mem_size) return;
  if (g_initialised && g_com_cpu == cpu) return;
  com_guest_reset();
  g_com_cpu = cpu;
  g_arena_base = COM_ARENA_BASE;
  g_arena_size = COM_ARENA_SIZE;
  if ((uint64_t)g_arena_base + g_arena_size > (uint64_t)cpu->mem_size) {
    g_arena_size = (cpu->mem_size > g_arena_base)
                       ? ((cpu->mem_size - g_arena_base) & ~0xFFFu)
                       : 0u;
  }
  g_arena_brk = 0;
  g_free_obj = 0;
  g_initialised = 1;
  if (!g_arena_size)
    win32_logf("com: guest memory %u bytes cannot host the COM arena at %08x",
               (unsigned)cpu->mem_size, (unsigned)COM_ARENA_BASE);
}


/* Diagnostic: every live guest object with its vtable, flagging slots that are not
 * import thunks (a thunk lives in [SREC_THUNK_LO, SREC_THUNK_LO + 16*count)). */
extern const unsigned g_thunk_count;

void com_guest_dump_objects(const char *why) {
  cpu_t *cpu = com_acquire_cpu();
  if (!cpu) return;
  srec_logf("com: objects at %s (kind, vtable slots)\n", why);
  for (int i = 0; i < 64; i++) {
    uint32_t addr, vt, kind, cls;
    if (!g_objects[i].addr) continue;
    addr = g_objects[i].addr;
    if (!addr || addr + 16u > cpu->mem_size) continue;
    vt = (uint32_t)load32(cpu, addr);
    kind = (uint32_t)load32(cpu, addr + 8);
    cls = (uint32_t)load32(cpu, addr + 12);
    srec_logf("com:   obj=%x vtbl=%x kind=%u cls=%u%s\n", (unsigned)addr,
              (unsigned)vt, (unsigned)kind, (unsigned)cls,
              vt ? "" : "   <-- NULL VTABLE");
    if (!vt || vt + 4u > cpu->mem_size) continue;
    for (unsigned s = 0; s < 24; s++) {
      uint32_t fn = (uint32_t)load32(cpu, vt + s * 4u);
      int ok = fn >= 0x00E00000u && fn < 0x00E00000u + g_thunk_count * 16u;
      srec_logf("com:     slot %u = %x%s\n", s, (unsigned)fn,
                ok ? "" : "   <-- NOT A THUNK");
    }
  }
}

void com_guest_reset(void) {
  g_initialised = 0;
  g_arena_brk = 0;
  g_free_obj = 0;
  g_nclasses = 0;
  g_objects_live = 0;
  g_objects_hwm = 0;
  memset(g_classes, 0, sizeof g_classes);
  memset(g_objects, 0, sizeof g_objects);
}

uint32_t com_guest_arena_base(void) { return g_arena_base; }
uint32_t com_guest_arena_used(void) { return g_arena_brk; }

uint32_t com_guest_alloc(uint32_t bytes, unsigned align) {
  cpu_t *cpu = com_acquire_cpu();
  uint32_t off, addr = 0;
  if (!cpu || !g_arena_size || !bytes) return 0;
  if (!align || (align & (align - 1u))) align = 16;
  if (bytes > 0x10000000u) return 0;
  com_lock_acquire();
  off = (g_arena_brk + (align - 1u)) & ~(uint32_t)(align - 1u);
  if (off <= g_arena_size && bytes <= g_arena_size - off) {
    addr = g_arena_base + off;
    if (g_range(cpu, addr, bytes)) {
      memset(cpu->mem + addr, 0, bytes);
      g_arena_brk = off + bytes;
    } else {
      addr = 0;
    }
  } else {
    win32_logf("com: arena exhausted (%u of %u bytes)", (unsigned)g_arena_brk,
               (unsigned)g_arena_size);
  }
  com_lock_release();
  return addr;
}

/* ====================================================================== */
/* 3. Thunk resolution: synthetic import name -> guest thunk address      */
/* ====================================================================== */
uint32_t com_guest_thunk_addr(const char *name) {
  if (!name || !*name) return 0;
  if (g_resolver) return g_resolver(name);
  if (!g_import_table_count) return 0;
  /* The generator groups imports per DLL.  Prefer the "com32" table, but fall
   * back to a full scan so a maintainer who renames the table still works. */
  for (int pass = 0; pass < 2; pass++) {
    for (unsigned t = 0; t < g_import_table_count; t++) {
      const srec_import_table *tab = &g_import_tables[t];
      if (!tab->descs || !tab->count) continue;
      if (pass == 0 && (!tab->dll || win32_stricmp(tab->dll, COM_IMPORT_DLL)))
        continue;
      for (unsigned i = 0; i < tab->count; i++) {
        const char *n = tab->descs[i].name;
        if (!n || strcmp(n, name)) continue;
        return SREC_THUNK_BASE +
               (uint32_t)tab->descs[i].thunk * (uint32_t)SREC_THUNK_STRIDE;
      }
    }
  }
  return 0;
}

void com_guest_set_thunk_resolver(com_thunk_resolver fn) { g_resolver = fn; }

/* ====================================================================== */
/* 4. Object table                                                        */
/* ====================================================================== */
static int obj_slot_find(uint32_t addr) {
  for (int i = 0; i < COM_MAX_OBJECTS; i++)
    if (g_objects[i].addr == addr) return i;
  return -1;
}

static int obj_slot_add(uint32_t addr, int cls) {
  for (int i = 0; i < COM_MAX_OBJECTS; i++) {
    if (!g_objects[i].addr) {
      g_objects[i].addr = addr;
      g_objects[i].cls = cls;
      g_objects_live++;
      if (g_objects_live > g_objects_hwm) {
        g_objects_hwm = g_objects_live;
        if ((g_objects_hwm % 256u) == 0u)
          win32_logf("com: objects live high-water %u (cap %d)",
                     g_objects_hwm, COM_MAX_OBJECTS);
      }
      return i;
    }
  }
  win32_logf("com: object table full (%d, live %u)", COM_MAX_OBJECTS,
             g_objects_live);
  return -1;
}

com_object *com_object_get(cpu_t *cpu, uint32_t guest_addr) {
  com_object *o;
  if (!cpu || !guest_addr) return 0;
  if (!g_initialised) com_guest_bind(cpu);
  if (!g_initialised) return 0;
  if (guest_addr < g_arena_base) return 0;
  if (guest_addr & 3u) return 0;
  if (guest_addr - g_arena_base + sizeof(com_object) > g_arena_brk) return 0;
  if (!g_range(cpu, guest_addr, (uint32_t)sizeof(com_object))) return 0;
  o = (com_object *)(cpu->mem + guest_addr);
  if (o->magic != COM_OBJECT_MAGIC) return 0;
  return o;
}

uint32_t *com_object_state(com_object *o) { return o ? o->state : 0; }

uint32_t com_addref(com_object *o) {
  if (!o || o->magic != COM_OBJECT_MAGIC) return 0;
  o->refcount++;
  return o->refcount;
}

uint32_t com_release(com_object *o) {
  uint32_t addr;
  int slot;
  if (!o || o->magic != COM_OBJECT_MAGIC || !g_com_cpu) return 0;
  if (o->refcount == 0) return 0;
  o->refcount--;
  if (o->refcount) return o->refcount;
  addr = (uint32_t)((uint8_t *)o - g_com_cpu->mem);
  slot = obj_slot_find(addr);
  if (o->cls < (uint32_t)g_nclasses && g_classes[o->cls].destroy)
    g_classes[o->cls].destroy(g_com_cpu, o);
  o->kind = COM_KIND_NONE;
  o->magic = 0;
  o->state[0] = g_free_obj;                 /* free-list link */
  g_free_obj = addr;
  if (slot >= 0) {
    g_objects[slot].addr = 0;
    g_objects[slot].cls = -1;
    if (g_objects_live) g_objects_live--;
  }
  return 0;
}

int com_guest_live_objects(void) {
  int n = 0;
  for (int i = 0; i < COM_MAX_OBJECTS; i++)
    if (g_objects[i].addr) n++;
  return n;
}

uint32_t com_guest_object_at(int index, const char **class_name) {
  int seen = 0;
  for (int i = 0; i < COM_MAX_OBJECTS; i++) {
    if (!g_objects[i].addr) continue;
    if (seen++ != index) continue;
    if (class_name) {
      int cls = g_objects[i].cls;
      *class_name = (cls >= 0 && cls < g_nclasses) ? g_classes[cls].name : "";
    }
    return g_objects[i].addr;
  }
  if (class_name) *class_name = 0;
  return 0;
}

/* ====================================================================== */
/* 5. vtable construction                                                 */
/* ====================================================================== */
static int class_find(const char *name) {
  for (int i = 0; i < g_nclasses; i++)
    if (!strcmp(g_classes[i].name, name)) return i;
  return -1;
}

void com_guest_set_destroy_handler(const char *class_name,
                                   void (*fn)(cpu_t *cpu, com_object *o)) {
  int cls = class_find(class_name);
  if (cls >= 0) g_classes[cls].destroy = fn;
}

static int class_build(cpu_t *cpu, const char *class_name,
                       const com_method *methods, int n) {
  uint32_t vtbl;
  if (g_nclasses >= COM_MAX_CLASSES) return -1;
  vtbl = com_guest_alloc((uint32_t)n * 4u, 16);
  if (!vtbl) return -1;
  for (int i = 0; i < n; i++) {
    uint32_t thunk = com_guest_thunk_addr(methods[i].name);
    if (!thunk) {
      win32_logf("com: no import thunk for %s -- merge port/com/gen/"
                 "com_imports.json into the import table", methods[i].name);
      return -1;
    }
    g_st32(cpu, vtbl + 4u * (uint32_t)i, thunk);
  }
  g_classes[g_nclasses].name = class_name;
  g_classes[g_nclasses].vtbl = vtbl;
  g_classes[g_nclasses].methods = methods;
  g_classes[g_nclasses].nmeth = n;
  g_classes[g_nclasses].destroy = 0;
  return g_nclasses++;
}

static uint32_t com_create_object_locked(const char *, const com_method *, int);
uint32_t com_create_object(const char *class_name, const com_method *methods,
                           int n) {
  uint32_t res;
  com_lock_acquire();
  res = com_create_object_locked(class_name, methods, n);
  com_lock_release();
  return res;
}

static uint32_t com_create_object_locked(const char *class_name,
                                         const com_method *methods,
                                         int n) {
  cpu_t *cpu = com_acquire_cpu();
  uint32_t addr;
  int cls;
  com_object *o;
  if (!cpu || !class_name || !methods || n <= 0 || n > 64) {
    win32_logf("com_create_object failed: cpu=%p class=%s methods=%p n=%d",
               (void *)cpu, class_name ? class_name : "(null)",
               (const void *)methods, n);
    return 0;
  }
  cls = class_find(class_name);
  if (cls < 0) {
    cls = class_build(cpu, class_name, methods, n);
    if (cls < 0) {
      win32_logf("com_create_object: class_build(%s, %d methods) failed",
                 class_name, n);
      return 0;
    }
  } else if (g_classes[cls].nmeth != n) {
    win32_logf("com: class %s rebuilt with a different method count",
               class_name);
    return 0;
  }
  if (g_free_obj) {
    addr = g_free_obj;
    g_free_obj = g_ld32(cpu, addr + COM_STATE_OFS);
    if (!g_range(cpu, addr, (uint32_t)sizeof(com_object))) return 0;
    memset(cpu->mem + addr, 0, sizeof(com_object));
  } else {
    addr = com_guest_alloc((uint32_t)sizeof(com_object), 16);
    if (!addr) {
      win32_logf("com_create_object: guest arena exhausted for %s", class_name);
      return 0;
    }
  }
  o = (com_object *)(cpu->mem + addr);
  o->vtbl = g_classes[cls].vtbl;
  o->refcount = 1;
  o->kind = COM_KIND_NONE;
  o->handle = 0;
  o->magic = COM_OBJECT_MAGIC;
  o->cls = (uint32_t)cls;
  if (obj_slot_add(addr, cls) < 0) {
    win32_logf("com_create_object: object table full for %s", class_name);
    o->magic = 0;
    return 0;
  }
  return addr;
}

/* ====================================================================== */
/* 6. Registry introspection                                              */
/* ====================================================================== */
static const com_class *class_of_guest(uint32_t addr) {
  int slot, cls;
  if (!addr) return 0;
  slot = obj_slot_find(addr);
  if (slot < 0) return 0;
  cls = g_objects[slot].cls;
  if (cls < 0 || cls >= g_nclasses) return 0;
  return &g_classes[cls];
}

/* A subsystem can claim a QueryInterface IID (return 1 and set *out). */
static int (*g_qi_hook)(cpu_t *cpu, uint32_t obj, uint32_t riid,
                        uint32_t *out_object);

void com_guest_set_qi_hook(int (*fn)(cpu_t *, uint32_t, uint32_t, uint32_t *)) {
  g_qi_hook = fn;
}

com_method_fn com_guest_slot_handler(uint32_t obj_guest, int slot) {
  const com_class *c = class_of_guest(obj_guest);
  if (!c || slot < 0 || slot >= c->nmeth) return 0;
  return c->methods[slot].fn;
}

int com_guest_slot_nargs(uint32_t obj_guest, int slot) {
  const com_class *c = class_of_guest(obj_guest);
  if (!c || slot < 0 || slot >= c->nmeth) return 0;
  return c->methods[slot].nargs;
}

const char *com_guest_method_name(uint32_t obj_guest, int slot) {
  const com_class *c = class_of_guest(obj_guest);
  if (!c || slot < 0 || slot >= c->nmeth) return 0;
  return c->methods[slot].name;
}

int com_guest_vtable_size(uint32_t obj_guest) {
  const com_class *c = class_of_guest(obj_guest);
  return c ? c->nmeth : 0;
}

const char *com_guest_class_name(uint32_t obj_guest) {
  const com_class *c = class_of_guest(obj_guest);
  return c ? c->name : 0;
}

uint32_t com_guest_dispatch(cpu_t *cpu, uint32_t obj_guest, int slot) {
  com_method_fn fn = com_guest_slot_handler(obj_guest, slot);
  if (!fn || !cpu) return COM_E_FAIL;
  fn(cpu);                 /* the handler pops this+args and sets cpu->pc */
  return cpu->eax;
}

/* ====================================================================== */
/* 7. QueryInterface support                                              */
/* ====================================================================== */
int com_guid_equal(const com_guid *a, const com_guid *b) {
  if (!a || !b) return 0;
  return a->data1 == b->data1 && a->data2 == b->data2 &&
         a->data3 == b->data3 && !memcmp(a->data4, b->data4, 8);
}

int com_guid_read(cpu_t *cpu, uint32_t addr, com_guid *out) {
  if (!addr || !out) return 0;
  if (!g_range(cpu, addr, COM_GUID_BYTES)) return 0;
  memcpy(out, cpu->mem + addr, COM_GUID_BYTES);
  return 1;
}

int com_guid_write(cpu_t *cpu, uint32_t addr, const com_guid *g) {
  if (!addr || !g) return 0;
  return com_gwrite(cpu, addr, g, COM_GUID_BYTES);
}

#define COM_IID_IS(x) com_guid_equal(iid, &(x))

static int com_kind_supports(const com_object *o, const com_guid *iid) {
  if (!iid || COM_IID_IS(COM_IID_UNKNOWN)) return 1;
  switch (o->kind) {
    case COM_KIND_DINPUT7:
      return COM_IID_IS(COM_IID_DINPUT) || COM_IID_IS(COM_IID_DINPUT2) ||
             COM_IID_IS(COM_IID_DINPUT7);
    case COM_KIND_DINPUT8:
      return COM_IID_IS(COM_IID_DINPUT8) || COM_IID_IS(COM_IID_DINPUT8W);
    case COM_KIND_DIDEV_KEYBOARD:
    case COM_KIND_DIDEV_MOUSE:
    case COM_KIND_DIDEV_JOYSTICK:
      /* One superset vtable serves IDirectInputDevice..7 (prefix) and
       * IDirectInputDevice8 (which only appends methods). */
      return COM_IID_IS(COM_IID_DIDEV) || COM_IID_IS(COM_IID_DIDEV2) ||
             COM_IID_IS(COM_IID_DIDEV7) || COM_IID_IS(COM_IID_DIDEV8) ||
             COM_IID_IS(COM_IID_DIDEV8W);
    case COM_KIND_DSOUND:
      return COM_IID_IS(COM_IID_DSOUND) || COM_IID_IS(COM_IID_DSOUND8);
    case COM_KIND_DSBUFFER:
      return COM_IID_IS(COM_IID_DSBUFFER) || COM_IID_IS(COM_IID_DSBUFFER8);
    case COM_KIND_D3D8:
      return COM_IID_IS(COM_IID_D3D8);
    default:
      return 0;
  }
}

int com_query_interface(cpu_t *cpu, com_object *o, uint32_t riid_guest,
                        uint32_t *vtbl_out) {
  com_guid iid;
  const com_guid *p = 0;
  if (!o || o->magic != COM_OBJECT_MAGIC) return COM_QI_NOIFACE;
  if (riid_guest) {
    if (!com_guid_read(cpu, riid_guest, &iid)) return COM_QI_NOIFACE;
    p = &iid;
  }
  if (!com_kind_supports(o, p)) return COM_QI_NOIFACE;
  if (vtbl_out) *vtbl_out = o->vtbl;
  return COM_QI_OK;
}

/* ====================================================================== */
/* 8. IUnknown: the three thunks every vtable shares                      */
/* ====================================================================== */
void win_com32_IUnknown_QueryInterface(cpu_t *cpu) {
  WIN_BEGIN(cpu);
  uint32_t self = COM_THIS(cpu);
  uint32_t riid = COM_ARG(cpu, 1);
  uint32_t ppv = COM_ARG(cpu, 2);
  com_object *o;
  if (!ppv) {
    WRET(cpu, 3, COM_E_POINTER);
    return;
  }
  g_st32(cpu, ppv, 0);
  o = com_object_get(cpu, self);
  if (!o || o->kind == COM_KIND_NONE) {
    WRET(cpu, 3, COM_E_POINTER);
    return;
  }
  if (g_qi_hook) {
    uint32_t claimed = 0;
    if (g_qi_hook(cpu, self, riid, &claimed) && claimed) {
      g_st32(cpu, ppv, claimed);
      /* the hook hands back a fresh reference */
      WRET(cpu, 3, COM_S_OK);
      return;
    }
  }
  if (com_query_interface(cpu, o, riid, 0) != COM_QI_OK) {
    WRET(cpu, 3, COM_E_NOINTERFACE);
    return;
  }
  com_addref(o);
  g_st32(cpu, ppv, self);
  WRET(cpu, 3, COM_S_OK);
}

void win_com32_IUnknown_AddRef(cpu_t *cpu) {
  WIN_BEGIN(cpu);
  WRET(cpu, 1, com_addref(com_object_get(cpu, COM_THIS(cpu))));
}

void win_com32_IUnknown_Release(cpu_t *cpu) {
  WIN_BEGIN(cpu);
  WRET(cpu, 1, com_release(com_object_get(cpu, COM_THIS(cpu))));
}

/* ====================================================================== */
/* 9. Guest callback / stub invocation helpers                            */
/* ====================================================================== */
uint32_t com_call_guest(cpu_t *cpu, uint32_t guest_fn, const uint32_t *args,
                        int nargs) {
  win32_guest_call_fn gc;
  uint32_t saved_pc, saved_halt, r;
  if (!cpu || !guest_fn) return COM_NO_GUEST_CALL;
  gc = win32_get_guest_call();
  if (!gc) return COM_NO_GUEST_CALL;
  saved_pc = cpu->pc;
  saved_halt = (uint32_t)cpu->halt;
  r = gc(cpu, guest_fn, args, (unsigned)nargs);
  cpu->pc = saved_pc;
  cpu->halt = (int)saved_halt;   /* a callback must not unwind the caller */
  return r;
}

uint32_t com_call_stub(cpu_t *cpu, void (*fn)(cpu_t *), const uint32_t *args,
                       int nargs) {
  uint32_t saved_esp, saved_pc, saved_eax, sp, r;
  int i;
  if (!cpu || !fn) return 0;
  saved_esp = cpu->esp;
  saved_pc = cpu->pc;
  saved_eax = cpu->eax;
  sp = saved_esp;
  for (i = nargs - 1; i >= 0; i--) {
    sp -= 4u;
    g_st32(cpu, sp, args[i]);
  }
  sp -= 4u;
  g_st32(cpu, sp, COM_FAKE_RET);          /* the callee's "return address" */
  cpu->esp = sp;
  fn(cpu);
  r = cpu->eax;
  cpu->esp = saved_esp;
  cpu->pc = saved_pc;
  cpu->eax = saved_eax;
  return r;
}

void com_guest_note_stub(const char *what) {
  static const char *seen[96];
  static int nseen;
  if (win32_trace_level < 1 || !what) return;
  for (int i = 0; i < nseen; i++)
    if (seen[i] == what) return;          /* literals: pointer identity */
  if (nseen < (int)(sizeof seen / sizeof seen[0])) seen[nseen++] = what;
  win32_logf("com: %s accepted (no-op)", what);
}

/* ====================================================================== */
/* 10. Literal prototypes for every synthetic import                      */
/*                                                                        */
/* com_guest.h declares these with an X-macro, but the port's tooling     */
/* (port/srec/gen_missing_stubs.py) scans the sources with a regex for     */
/* `win_* (`.  The block below is generated by gen_fragment.py and exists  */
/* so that every COM stub is recognised as "already implemented" and no    */
/* duplicate no-op lands in win32_missing.c after the import merge.        */
/* ---- BEGIN COM_STUB_PROTOTYPES (generated) ---- */
void win_com32_IUnknown_QueryInterface(cpu_t *cpu);
void win_com32_IUnknown_AddRef(cpu_t *cpu);
void win_com32_IUnknown_Release(cpu_t *cpu);
void win_com32_IDirectInput_CreateDevice(cpu_t *cpu);
void win_com32_IDirectInput_EnumDevices(cpu_t *cpu);
void win_com32_IDirectInput_GetDeviceStatus(cpu_t *cpu);
void win_com32_IDirectInput_RunControlPanel(cpu_t *cpu);
void win_com32_IDirectInput_Initialize(cpu_t *cpu);
void win_com32_IDirectInput_CreateDeviceEx(cpu_t *cpu);
void win_com32_IDirectInput8_FindDevice(cpu_t *cpu);
void win_com32_IDirectInput8_EnumDevicesBySemantics(cpu_t *cpu);
void win_com32_IDirectInput8_ConfigureDevices(cpu_t *cpu);
void win_com32_IDirectInputDevice8_GetCapabilities(cpu_t *cpu);
void win_com32_IDirectInputDevice8_EnumObjects(cpu_t *cpu);
void win_com32_IDirectInputDevice8_GetProperty(cpu_t *cpu);
void win_com32_IDirectInputDevice8_SetProperty(cpu_t *cpu);
void win_com32_IDirectInputDevice8_Acquire(cpu_t *cpu);
void win_com32_IDirectInputDevice8_Unacquire(cpu_t *cpu);
void win_com32_IDirectInputDevice8_GetDeviceState(cpu_t *cpu);
void win_com32_IDirectInputDevice8_GetDeviceData(cpu_t *cpu);
void win_com32_IDirectInputDevice8_SetDataFormat(cpu_t *cpu);
void win_com32_IDirectInputDevice8_SetEventNotification(cpu_t *cpu);
void win_com32_IDirectInputDevice8_SetCooperativeLevel(cpu_t *cpu);
void win_com32_IDirectInputDevice8_GetObjectInfo(cpu_t *cpu);
void win_com32_IDirectInputDevice8_GetDeviceInfo(cpu_t *cpu);
void win_com32_IDirectInputDevice8_RunControlPanel(cpu_t *cpu);
void win_com32_IDirectInputDevice8_Initialize(cpu_t *cpu);
void win_com32_IDirectInputDevice8_CreateEffect(cpu_t *cpu);
void win_com32_IDirectInputDevice8_EnumEffects(cpu_t *cpu);
void win_com32_IDirectInputDevice8_GetEffectInfo(cpu_t *cpu);
void win_com32_IDirectInputDevice8_GetForceFeedbackState(cpu_t *cpu);
void win_com32_IDirectInputDevice8_SendForceFeedbackCommand(cpu_t *cpu);
void win_com32_IDirectInputDevice8_EnumCreatedEffectObjects(cpu_t *cpu);
void win_com32_IDirectInputDevice8_Escape(cpu_t *cpu);
void win_com32_IDirectInputDevice8_Poll(cpu_t *cpu);
void win_com32_IDirectInputDevice8_SendDeviceData(cpu_t *cpu);
void win_com32_IDirectInputDevice8_EnumEffectsInFile(cpu_t *cpu);
void win_com32_IDirectInputDevice8_WriteEffectToFile(cpu_t *cpu);
void win_com32_IDirectInputDevice8_BuildActionMap(cpu_t *cpu);
void win_com32_IDirectInputDevice8_SetActionMap(cpu_t *cpu);
void win_com32_IDirectInputDevice8_GetImageInfo(cpu_t *cpu);
void win_com32_IDirectSound8_CreateSoundBuffer(cpu_t *cpu);
void win_com32_IDirectSound8_GetCaps(cpu_t *cpu);
void win_com32_IDirectSound8_DuplicateSoundBuffer(cpu_t *cpu);
void win_com32_IDirectSound8_SetCooperativeLevel(cpu_t *cpu);
void win_com32_IDirectSound8_Compact(cpu_t *cpu);
void win_com32_IDirectSound8_GetSpeakerConfig(cpu_t *cpu);
void win_com32_IDirectSound8_SetSpeakerConfig(cpu_t *cpu);
void win_com32_IDirectSound8_Initialize(cpu_t *cpu);
void win_com32_IDirectSoundBuffer8_GetCaps(cpu_t *cpu);
void win_com32_IDirectSoundBuffer8_GetCurrentPosition(cpu_t *cpu);
void win_com32_IDirectSoundBuffer8_GetFormat(cpu_t *cpu);
void win_com32_IDirectSoundBuffer8_GetVolume(cpu_t *cpu);
void win_com32_IDirectSoundBuffer8_GetPan(cpu_t *cpu);
void win_com32_IDirectSoundBuffer8_GetFrequency(cpu_t *cpu);
void win_com32_IDirectSoundBuffer8_GetStatus(cpu_t *cpu);
void win_com32_IDirectSoundBuffer8_Initialize(cpu_t *cpu);
void win_com32_IDirectSoundBuffer8_Lock(cpu_t *cpu);
void win_com32_IDirectSoundBuffer8_Play(cpu_t *cpu);
void win_com32_IDirectSoundBuffer8_SetCurrentPosition(cpu_t *cpu);
void win_com32_IDirectSoundBuffer8_SetFormat(cpu_t *cpu);
void win_com32_IDirectSoundBuffer8_SetVolume(cpu_t *cpu);
void win_com32_IDirectSoundBuffer8_SetPan(cpu_t *cpu);
void win_com32_IDirectSoundBuffer8_SetFrequency(cpu_t *cpu);
void win_com32_IDirectSoundBuffer8_Stop(cpu_t *cpu);
void win_com32_IDirectSoundBuffer8_Unlock(cpu_t *cpu);
void win_com32_IDirectSoundBuffer8_GetObjectInPath(cpu_t *cpu);
void win_com32_IDirectSound3DListener_GetAllParameters(cpu_t *cpu);
void win_com32_IDirectSound3DListener_SetAllParameters(cpu_t *cpu);
void win_com32_IDirectSound3DListener_GetDistanceFactor(cpu_t *cpu);
void win_com32_IDirectSound3DListener_SetDistanceFactor(cpu_t *cpu);
void win_com32_IDirectSound3DListener_GetDopplerFactor(cpu_t *cpu);
void win_com32_IDirectSound3DListener_SetDopplerFactor(cpu_t *cpu);
void win_com32_IDirectSound3DListener_GetOrientation(cpu_t *cpu);
void win_com32_IDirectSound3DListener_SetOrientation(cpu_t *cpu);
void win_com32_IDirectSound3DListener_GetPosition(cpu_t *cpu);
void win_com32_IDirectSound3DListener_SetPosition(cpu_t *cpu);
void win_com32_IDirectSound3DListener_GetRolloffFactor(cpu_t *cpu);
void win_com32_IDirectSound3DListener_SetRolloffFactor(cpu_t *cpu);
void win_com32_IDirectSound3DListener_GetVelocity(cpu_t *cpu);
void win_com32_IDirectSound3DListener_SetVelocity(cpu_t *cpu);
void win_com32_IDirectSound3DListener_CommitDeferredSettings(cpu_t *cpu);
void win_com32_IDirectSound3DBuffer_GetAllParameters(cpu_t *cpu);
void win_com32_IDirectSound3DBuffer_GetConeAngles(cpu_t *cpu);
void win_com32_IDirectSound3DBuffer_GetConeOrientation(cpu_t *cpu);
void win_com32_IDirectSound3DBuffer_GetConeOutsideVolume(cpu_t *cpu);
void win_com32_IDirectSound3DBuffer_GetMaxDistance(cpu_t *cpu);
void win_com32_IDirectSound3DBuffer_GetMinDistance(cpu_t *cpu);
void win_com32_IDirectSound3DBuffer_GetMode(cpu_t *cpu);
void win_com32_IDirectSound3DBuffer_GetPosition(cpu_t *cpu);
void win_com32_IDirectSound3DBuffer_GetVelocity(cpu_t *cpu);
void win_com32_IDirectSound3DBuffer_SetAllParameters(cpu_t *cpu);
void win_com32_IDirectSound3DBuffer_SetConeAngles(cpu_t *cpu);
void win_com32_IDirectSound3DBuffer_SetConeOrientation(cpu_t *cpu);
void win_com32_IDirectSound3DBuffer_SetConeOutsideVolume(cpu_t *cpu);
void win_com32_IDirectSound3DBuffer_SetMaxDistance(cpu_t *cpu);
void win_com32_IDirectSound3DBuffer_SetMinDistance(cpu_t *cpu);
void win_com32_IDirectSound3DBuffer_SetMode(cpu_t *cpu);
void win_com32_IDirectSound3DBuffer_SetPosition(cpu_t *cpu);
void win_com32_IDirectSound3DBuffer_SetVelocity(cpu_t *cpu);
void win_com32_IDirect3D8_RegisterSoftwareDevice(cpu_t *cpu);
void win_com32_IDirect3D8_GetAdapterCount(cpu_t *cpu);
void win_com32_IDirect3D8_GetAdapterIdentifier(cpu_t *cpu);
void win_com32_IDirect3D8_GetAdapterModeCount(cpu_t *cpu);
void win_com32_IDirect3D8_EnumAdapterModes(cpu_t *cpu);
void win_com32_IDirect3D8_GetAdapterDisplayMode(cpu_t *cpu);
void win_com32_IDirect3D8_CheckDeviceType(cpu_t *cpu);
void win_com32_IDirect3D8_CheckDeviceFormat(cpu_t *cpu);
void win_com32_IDirect3D8_CheckDeviceMultiSampleType(cpu_t *cpu);
void win_com32_IDirect3D8_CheckDepthStencilMatch(cpu_t *cpu);
void win_com32_IDirect3D8_GetDeviceCaps(cpu_t *cpu);
void win_com32_IDirect3D8_GetAdapterMonitor(cpu_t *cpu);
void win_com32_IDirect3D8_CreateDevice(cpu_t *cpu);
/* ---- END COM_STUB_PROTOTYPES ---- */

/* ====================================================================== */
/* 11. Well-known GUIDs and IIDs                                          */
/* ====================================================================== */
/* {6F1D2B61-D5A0-11CF-BFC7-444553540000} */
const com_guid COM_GUID_SYSKEYBOARD = { 0x6F1D2B61u, 0xD5A0, 0x11CF,
  { 0xBF, 0xC7, 0x44, 0x45, 0x53, 0x54, 0x00, 0x00 } };
/* {6F1D2B60-D5A0-11CF-BFC7-444553540000} */
const com_guid COM_GUID_SYSMOUSE = { 0x6F1D2B60u, 0xD5A0, 0x11CF,
  { 0xBF, 0xC7, 0x44, 0x45, 0x53, 0x54, 0x00, 0x00 } };
/* {6F1D2B70-D5A0-11CF-BFC7-444553540000} */
const com_guid COM_GUID_JOYSTICK = { 0x6F1D2B70u, 0xD5A0, 0x11CF,
  { 0xBF, 0xC7, 0x44, 0x45, 0x53, 0x54, 0x00, 0x00 } };
/* {6F1D2B80-D5A0-11CF-BFC7-444553540000} */
const com_guid COM_GUID_SYSJOYSTICK = { 0x6F1D2B80u, 0xD5A0, 0x11CF,
  { 0xBF, 0xC7, 0x44, 0x45, 0x53, 0x54, 0x00, 0x00 } };
/* {6F1D2B71-D5A0-11CF-BFC7-444553540000} */
const com_guid COM_GUID_GAMEPAD = { 0x6F1D2B71u, 0xD5A0, 0x11CF,
  { 0xBF, 0xC7, 0x44, 0x45, 0x53, 0x54, 0x00, 0x00 } };

/* {00000000-0000-0000-C000-000000000046} */
const com_guid COM_IID_UNKNOWN = { 0x00000000u, 0x0000, 0x0000,
  { 0xC0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x46 } };
/* {89521360-AA8A-11CF-BFC7-444553540000} */
const com_guid COM_IID_DINPUT = { 0x89521360u, 0xAA8A, 0x11CF,
  { 0xBF, 0xC7, 0x44, 0x45, 0x53, 0x54, 0x00, 0x00 } };
/* {5944E662-AA8A-11CF-BFC7-444553540000} */
const com_guid COM_IID_DINPUT2 = { 0x5944E662u, 0xAA8A, 0x11CF,
  { 0xBF, 0xC7, 0x44, 0x45, 0x53, 0x54, 0x00, 0x00 } };
/* {9A4CB684-236D-11D3-8E9D-00C04F6844AE} */
const com_guid COM_IID_DINPUT7 = { 0x9A4CB684u, 0x236Du, 0x11D3,
  { 0x8E, 0x9D, 0x00, 0xC0, 0x4F, 0x68, 0x44, 0xAE } };
/* {BF798030-483A-4DA2-995D-64ED36970054} -- IID_IDirectInput8A */
const com_guid COM_IID_DINPUT8 = { 0xBF798030u, 0x483Au, 0x4DA2,
  { 0x99, 0x5D, 0x64, 0xED, 0x36, 0x97, 0x00, 0x54 } };
/* {BF798031-483A-4DA2-995D-64ED36970054} -- IID_IDirectInput8W */
const com_guid COM_IID_DINPUT8W = { 0xBF798031u, 0x483Au, 0x4DA2,
  { 0x99, 0x5D, 0x64, 0xED, 0x36, 0x97, 0x00, 0x54 } };
/* {5944E680-C92E-11CF-BFC7-444553540000} */
const com_guid COM_IID_DIDEV = { 0x5944E680u, 0xC92E, 0x11CF,
  { 0xBF, 0xC7, 0x44, 0x45, 0x53, 0x54, 0x00, 0x00 } };
/* {5944E682-C92E-11CF-BFC7-444553540000} */
const com_guid COM_IID_DIDEV2 = { 0x5944E682u, 0xC92E, 0x11CF,
  { 0xBF, 0xC7, 0x44, 0x45, 0x53, 0x54, 0x00, 0x00 } };
/* {57D7C6BC-3E56-11D3-8E9D-00C04F6844AE} */
const com_guid COM_IID_DIDEV7 = { 0x57D7C6BCu, 0x3E56, 0x11D3,
  { 0x8E, 0x9D, 0x00, 0xC0, 0x4F, 0x68, 0x44, 0xAE } };
/* {54D41080-DC15-4833-A41B-748F73A38179} -- IID_IDirectInputDevice8A */
const com_guid COM_IID_DIDEV8 = { 0x54D41080u, 0xDC15, 0x4833,
  { 0xA4, 0x1B, 0x74, 0x8F, 0x73, 0xA3, 0x81, 0x79 } };
/* {54D41081-DC15-4833-A41B-748F73A38179} -- IID_IDirectInputDevice8W */
const com_guid COM_IID_DIDEV8W = { 0x54D41081u, 0xDC15, 0x4833,
  { 0xA4, 0x1B, 0x74, 0x8F, 0x73, 0xA3, 0x81, 0x79 } };
/* {279AFA83-4981-11CE-A521-0020AF0BE560} */
const com_guid COM_IID_DSOUND = { 0x279AFA83u, 0x4981, 0x11CE,
  { 0xA5, 0x21, 0x00, 0x20, 0xAF, 0x0B, 0xE5, 0x60 } };
/* {C50A7E93-F395-4834-9EF6-7FA99DE50966} */
const com_guid COM_IID_DSOUND8 = { 0xC50A7E93u, 0xF395, 0x4834,
  { 0x9E, 0xF6, 0x7F, 0xA9, 0x9D, 0xE5, 0x09, 0x66 } };
/* {279AFA85-4981-11CE-A521-0020AF0BE560} */
const com_guid COM_IID_DSBUFFER = { 0x279AFA85u, 0x4981, 0x11CE,
  { 0xA5, 0x21, 0x00, 0x20, 0xAF, 0x0B, 0xE5, 0x60 } };
/* {6825A449-7524-4D82-920F-50E36AB3AB1E} */
const com_guid COM_IID_DSBUFFER8 = { 0x6825A449u, 0x7524, 0x4D82,
  { 0x92, 0x0F, 0x50, 0xE3, 0x6A, 0xB3, 0xAB, 0x1E } };
/* {1DD9E8DA-1C77-4D40-B0CF-98FEFDFF9512} */
const com_guid COM_IID_D3D8 = { 0x1DD9E8DAu, 0x1C77, 0x4D40,
  { 0xB0, 0xCF, 0x98, 0xFE, 0xFD, 0xFF, 0x95, 0x12 } };
