/* PE loader / module linker implementation.  See loader.h. */
#include "loader.h"
#include "imports_gen.h"
#include "mini.h"

#ifndef SREC_IMAGE_TOO_BIG
#define SREC_IMAGE_TOO_BIG (96u * 1024u * 1024u)
#endif

static srec_loaded_module g_loaded[16];
static unsigned g_loaded_count;

/* ------------------------------------------------------------ PE parsing */
#define R16(p, off) (*(const uint16_t *)((p) + (off)))
#define R32(p, off) (*(const uint32_t *)((p) + (off)))

/* The file name part of a module path ("C:\MXR.dll" -> "MXR.dll"). */
static const char *module_basename(const char *p) {
  const char *b = p;
  if (!p) return "";
  for (const char *q = p; *q; q++)
    if (*q == '/' || *q == '\\') b = q + 1;
  return b;
}

/* Compare two module names ignoring case, directory and the ".dll"/".exe"
 * extension.  The engine asks for its class libraries by full path
 * (LoadLibraryA("C:\MXR.dll")), while the loaded-module table stores the
 * install-relative name, so both sides are compared by file name only. */
static int same_module(const char *a, const char *b) {
  a = module_basename(a);
  b = module_basename(b);
  while (*a && *b) {
    char ca = *a, cb = *b;
    if (cb == '.') break;
    if (ca >= 'A' && ca <= 'Z') ca = (char)(ca + 32);
    if (cb >= 'A' && cb <= 'Z') cb = (char)(cb + 32);
    if (ca != cb) return 0;
    a++; b++;
  }
  if (*b != 0 && *b != '.') return 0;
  if (*a != 0 && *a != '.') return 0;
  return 1;
}


typedef struct pe_view {
  const uint8_t *d;
  uint32_t size;
  uint32_t nsec;
  uint32_t opt_off;
  uint32_t entry_rva;
  uint32_t image_base;
  uint32_t size_image;
  uint32_t size_headers;
  uint32_t reloc_rva, reloc_size;
  uint32_t import_rva, import_size;
  uint32_t export_rva, export_size;
  uint32_t sec_off;
} pe_view;

static int pe_parse(const uint8_t *d, uint32_t size, pe_view *v) {
  if (size < 0x40 || d[0] != 'M' || d[1] != 'Z') return -1;
  uint32_t nt = R32(d, 0x3C);
  if (nt + 24 > size || d[nt] != 'P' || d[nt + 1] != 'E') return -1;
  v->d = d;
  v->size = size;
  uint32_t coff = nt + 4;
  v->nsec = R16(d, coff + 2);
  uint32_t opt_size = R16(d, coff + 16);
  v->opt_off = coff + 20;
  if (v->opt_off + opt_size > size) return -1;
  if (R16(d, v->opt_off) != 0x10B) return -1;  /* PE32 only */
  v->entry_rva = R32(d, v->opt_off + 16);
  v->image_base = R32(d, v->opt_off + 28);
  v->size_image = R32(d, v->opt_off + 56);
  v->size_headers = R32(d, v->opt_off + 60);
  uint32_t ndirs = R32(d, v->opt_off + 92);
  if (ndirs > 16) ndirs = 16;
  v->reloc_rva = v->reloc_size = 0;
  v->import_rva = v->import_size = 0;
  v->export_rva = v->export_size = 0;
  for (uint32_t i = 0; i < ndirs; i++) {
    uint32_t rva = R32(d, v->opt_off + 96 + i * 8);
    uint32_t sz = R32(d, v->opt_off + 100 + i * 8);
    if (i == 0) { v->export_rva = rva; v->export_size = sz; }
    else if (i == 1) { v->import_rva = rva; v->import_size = sz; }
    else if (i == 5) { v->reloc_rva = rva; v->reloc_size = sz; }
  }
  v->sec_off = v->opt_off + opt_size;
  if (v->sec_off + v->nsec * 40 > size) return -1;
  return 0;
}

static uint32_t pe_rva_to_off(const pe_view *v, uint32_t rva) {
  for (uint32_t i = 0; i < v->nsec; i++) {
    uint32_t s = v->sec_off + i * 40;
    uint32_t vsize = R32(v->d, s + 8);
    uint32_t va = R32(v->d, s + 12);
    uint32_t rawsize = R32(v->d, s + 16);
    uint32_t rawptr = R32(v->d, s + 20);
    uint32_t span = vsize > rawsize ? vsize : rawsize;
    if (rva >= va && rva < va + span) {
      uint32_t delta = rva - va;
      if (delta >= rawsize) return 0;  /* zero-filled tail (BSS) */
      if (rawptr + delta >= v->size) return 0;
      return rawptr + delta;
    }
  }
  return 0;
}

/* -------------------------------------------------------------- mapping */
static int map_image(cpu_t *c, const pe_view *v, uint32_t base) {
  if (v->size_image == 0 || v->size_image > SREC_IMAGE_TOO_BIG) return -1;
  if (base + v->size_image > c->mem_size) return -1;
  memset(c->mem + base, 0, v->size_image);
  /* headers */
  uint32_t hdr = v->size_headers < v->size ? v->size_headers : v->size;
  memcpy(c->mem + base, v->d, hdr);
  /* sections */
  for (uint32_t i = 0; i < v->nsec; i++) {
    uint32_t s = v->sec_off + i * 40;
    uint32_t vsize = R32(v->d, s + 8);
    uint32_t va = R32(v->d, s + 12);
    uint32_t rawsize = R32(v->d, s + 16);
    uint32_t rawptr = R32(v->d, s + 20);
    uint32_t n = rawsize < vsize ? rawsize : vsize;
    if (n == 0) continue;
    if (rawptr + n > v->size) n = v->size > rawptr ? v->size - rawptr : 0;
    if (va + n > v->size_image) n = v->size_image > va ? v->size_image - va : 0;
    memcpy(c->mem + base + va, v->d + rawptr, n);
  }
  return 0;
}

static void apply_relocs(cpu_t *c, uint32_t image_base, uint32_t image_size,
                         const pe_view *v, uint32_t old_base, uint32_t new_base) {
  if (!v->reloc_rva || !v->reloc_size) return;
  int32_t delta = (int32_t)(new_base - old_base);
  if (delta == 0) return;
  /* The metadata lives in the *mapped* image, where an RVA is a direct offset. */
  const uint8_t *d = c->mem + image_base;
  uint32_t off = v->reloc_rva;
  uint32_t end = off + v->reloc_size;
  if (end > image_size) end = image_size;
  while (off + 8 <= end) {
    uint32_t page = R32(d, off);
    uint32_t blk = R32(d, off + 4);
    if (blk < 8 || off + blk > end) break;
    uint32_t n = (blk - 8) / 2;
    for (uint32_t i = 0; i < n; i++) {
      uint16_t e = R16(d, off + 8 + i * 2);
      uint32_t type = e >> 12;
      uint32_t where = new_base + page + (e & 0xFFF);
      if (type == 3 && where + 4 <= c->mem_size) {        /* HIGHLOW */
        uint32_t val = (uint32_t)load32(c, where);
        store32(c, where, (uint32_t)(val + (uint32_t)delta));
      } else if (type == 1 && where + 2 <= c->mem_size) { /* HIGH */
        uint16_t hi = (uint16_t)load16(c, where);
        store16(c, where, (uint16_t)(hi + (uint16_t)((uint32_t)delta >> 16)));
      }
    }
    off += blk;
  }
}

/* ------------------------------------------------------------- exports */
static const srec_export *descriptor_exports(const srec_module_desc *d,
                                             unsigned *count) {
  *count = d->export_count;
  return d->exports;
}

static uint32_t find_in_module(const srec_loaded_module *m, const char *name,
                               uint32_t ordinal) {
  unsigned n;
  const srec_export *ex = descriptor_exports(m->desc, &n);
  for (unsigned i = 0; i < n; i++) {
    if (name) {
      if (ex[i].name && strcmp(ex[i].name, name) == 0)
        return m->base + ex[i].rva;
    } else if (ex[i].ordinal == ordinal && !ex[i].name) {
      return m->base + ex[i].rva;
    }
  }
  /* fall back: ordinal match regardless of name presence */
  for (unsigned i = 0; i < n; i++)
    if (ordinal && ex[i].ordinal == ordinal) return m->base + ex[i].rva;
  return 0;
}

uint32_t srec_find_export(const char *dll, const char *name, uint32_t ordinal) {
  for (unsigned i = 0; i < g_loaded_count; i++) {
    if (!same_module(g_loaded[i].desc->file, dll)) continue;
    uint32_t addr = find_in_module(&g_loaded[i], name, ordinal);
    if (addr) return addr;
  }
  return 0;
}

/* ------------------------------------------------------------- imports */
static uint32_t resolve_win32(const char *dll, const char *name,
                              uint32_t ordinal) {
  for (unsigned t = 0; t < g_import_table_count; t++) {
    const srec_import_table *tab = &g_import_tables[t];
    if (!same_module(tab->dll, dll)) continue;
    for (unsigned i = 0; i < tab->count; i++) {
      const srec_import_desc *d = &tab->descs[i];
      if (name && d->name && strcmp(d->name, name) == 0)
        return SREC_THUNK_BASE + (uint32_t)d->thunk * SREC_THUNK_STRIDE;
      if (!name && d->ordinal == ordinal)
        return SREC_THUNK_BASE + (uint32_t)d->thunk * SREC_THUNK_STRIDE;
    }
  }
  return 0;
}

static int bind_imports(cpu_t *c, const srec_loaded_module *m) {
  const uint8_t *d = c->mem + m->base;
  pe_view v;
  if (pe_parse(d, m->image_size, &v) != 0) return -1;
  if (!v.import_rva) return 0;
  uint32_t off = v.import_rva;
  for (unsigned i = 0; i < 512; i++) {
    uint32_t desc = off + i * 20;
    uint32_t name_rva = R32(d, desc + 12);
    uint32_t iat = R32(d, desc + 16);
    if (!name_rva && !iat) break;
    char dll[64];
    unsigned k = 0;
    for (; k < 63; k++) {
      char ch = (char)d[name_rva + k];
      if (!ch) break;
      dll[k] = ch;
    }
    dll[k] = 0;
    /* the import table names modules as "kernel32.dll" while the thunk and
     * module tables use the stem ("kernel32"), so trim the extension */
    for (unsigned z = 0; z < k; z++) {
      if (dll[z] == '.') { dll[z] = 0; break; }
    }
    int is_game_dll = 0;
    for (unsigned g = 0; g < g_module_count; g++) {
      if (same_module(g_modules[g].file, dll)) { is_game_dll = 1; break; }
    }
    uint32_t ilt = R32(d, desc);
    uint32_t thunk_rva = ilt ? ilt : iat;
    for (uint32_t j = 0; iat && j < 4096; j++) {
      uint32_t t = R32(d, thunk_rva + j * 4);
      if (!t) break;
      const char *fname = 0;
      uint32_t ordinal = 0;
      if (t & 0x80000000u) {
        ordinal = t & 0xFFFF;
      } else {
        fname = (const char *)(d + t + 2);
      }
      uint32_t target = 0;
      /* a subsystem may replace a legacy module wholesale (Bink -> our decoder) */
      extern int win_binkw32_override_import(const char *, const char *, uint32_t,
                                             uint32_t *) __attribute__((weak));
      if (win_binkw32_override_import &&
          win_binkw32_override_import(dll, fname, ordinal, &target) && target) {
        store32(c, m->base + iat + j * 4, target);
        continue;
      }
      if (is_game_dll) {
        target = srec_find_export(dll, fname, ordinal);
      } else {
        target = resolve_win32(dll, fname, ordinal);
      }
      if (!target) {
        srec_logf("unresolved import %s!%s\n", dll, fname ? fname : "?");
        return -2;
      }
      store32(c, m->base + iat + j * 4, target);
    }
  }
  return 0;
}

/* ---------------------------------------------------------- public API */
int srec_load_module(cpu_t *c, const srec_module_desc *desc, const uint8_t *pe,
                     uint32_t size, srec_loaded_module *out) {
  pe_view v;
  if (pe_parse(pe, size, &v) != 0) {
    srec_logf("bad PE: %s\n", desc->file);
    return -1;
  }
  uint32_t base = desc->assigned_base;
  if (map_image(c, &v, base) != 0) {
    srec_logf("cannot map %s at %x (image %d)\n", desc->file,
              (unsigned)base, (int)v.size_image);
    return -1;
  }
  if (base != v.image_base)
    apply_relocs(c, base, v.size_image, &v, v.image_base, base);
  out->desc = desc;
  out->base = base;
  out->image_size = v.size_image;
  out->mapped = 1;
  g_loaded[g_loaded_count < 15 ? g_loaded_count++ : 15] = *out;
  return 0;
}

int srec_load_all(cpu_t *c, srec_read_file_fn read_fn, void *user) {
  g_loaded_count = 0;
  const uint8_t *data[16];
  uint32_t sizes[16];
  /* phase 1: map everything so exports exist before any import is resolved */
  for (unsigned i = 0; i < g_module_count; i++) {
    data[i] = 0;
    sizes[i] = 0;
    if (read_fn(g_modules[i].file, &data[i], &sizes[i], user) != 0 || !data[i]) {
      srec_logf("missing module file: %s\n", g_modules[i].file);
      return -1;
    }
    srec_loaded_module m;
    if (srec_load_module(c, &g_modules[i], data[i], sizes[i], &m) != 0) return -2;
  }
  /* phase 2: bind imports now that every export is known */
  for (unsigned i = 0; i < g_loaded_count; i++) {
    int r = bind_imports(c, &g_loaded[i]);
    if (r != 0) {
      srec_logf("import binding failed for %s (%d)\n", g_loaded[i].desc->file, r);
      return r;
    }
  }
  return 0;
}

uint32_t srec_game_entry(void) {
  for (unsigned i = 0; i < g_loaded_count; i++) {
    if (g_loaded[i].desc->entry_rva) {
      /* Enclave.exe is the only module with a program entry point */
      return g_loaded[i].base + g_loaded[i].desc->entry_rva;
    }
  }
  return 0;
}

/* ------------------------------------------------ static-import attach order
 * A Windows process initialises *before* its entry point: the loader maps every
 * statically imported DLL and calls its DllMain(DLL_PROCESS_ATTACH), a DLL's
 * imports before the DLL itself.  The engine depends on that order.  MRTC keeps
 * one process-wide object manager ("MRTC_ObjectManagerGlobalAllocator:<pid>" in
 * the environment) and the first module that initialises *creates* it, every
 * later module attaches to it; the descriptor of the creator lives in the
 * manager.  Running DllMain only on the guest's own LoadLibraryA calls makes the
 * executable's CRT initialiser run first, so the exe would create the object
 * manager that the engine's MRTC host (MCCDyn.dll) then refuses to attach to
 * (its DllMain returns 0 and the object manager stays without the engine's
 * owner module).
 */

static const srec_loaded_module *loaded_by_base(uint32_t base) {
  for (unsigned i = 0; i < g_loaded_count; i++)
    if (g_loaded[i].mapped && g_loaded[i].base == base) return &g_loaded[i];
  return 0;
}

static uint32_t g_attach_mark[16];
static unsigned g_attach_mark_n;
static unsigned g_attach_calls;

static int attach_marked(uint32_t base) {
  for (unsigned i = 0; i < g_attach_mark_n; i++)
    if (g_attach_mark[i] == base) return 1;
  return 0;
}

static void attach_walk(cpu_t *c, uint32_t base, uint32_t exe_base,
                        srec_attach_fn attach) {
  const srec_loaded_module *m = loaded_by_base(base);
  if (!m || attach_marked(base)) return;
  if (g_attach_mark_n < 16) g_attach_mark[g_attach_mark_n++] = base;
  /* the mapped image indexes by RVA, so its import directory can be read in
   * place (the shim's PE parser does the same when it binds imports) */
  const uint8_t *d = c->mem + base;
  uint32_t nt = R32(d, 0x3C);
  if (nt + 24 > m->image_size) return;
  uint32_t opt = nt + 24;
  if (R16(d, opt) != 0x10B) return;                 /* PE32 only */
  uint32_t import_rva = R32(d, opt + 96 + 8);       /* data directory 1 */
  if (import_rva && import_rva + 20 <= m->image_size) {
    for (unsigned i = 0; i < 512; i++) {
      uint32_t desc = import_rva + i * 20;
      if (desc + 20 > m->image_size) break;
      uint32_t name_rva = R32(d, desc + 12);
      if (!name_rva) break;
      char dll[64];
      unsigned k = 0;
      for (; k < sizeof dll - 1; k++) {
        char ch = (char)d[name_rva + k];
        if (!ch) break;
        dll[k] = ch;
      }
      dll[k] = 0;
      uint32_t dep = 0;
      for (unsigned g = 0; g < g_loaded_count; g++) {
        if (g_loaded[g].mapped && same_module(g_loaded[g].desc->file, dll)) {
          dep = g_loaded[g].base;
          break;
        }
      }
      if (dep) attach_walk(c, dep, exe_base, attach);
    }
  }
  if (base != exe_base) {           /* imports first, like the loader */
    attach(c, base);
    g_attach_calls++;
  }
}

int srec_attach_static_imports(cpu_t *c, srec_attach_fn attach) {
  uint32_t exe = 0;
  g_attach_mark_n = 0;
  g_attach_calls = 0;
  for (unsigned i = 0; i < g_loaded_count; i++) {
    if (g_loaded[i].desc->entry_rva) {   /* the only module with an entry point */
      exe = g_loaded[i].base;
      break;
    }
  }
  if (!exe || !attach) return 0;
  attach_walk(c, exe, exe, attach);
  return (int)g_attach_calls;
}

/* ------------------------------------------------------------------ run-time
 * Module lookup for the Win32 shim: the guest calls LoadLibraryA/GetProcAddress
 * for the game DLLs, which are already mapped here, so the shim needs to answer
 * with the bases this loader assigned.
 */

/* Return the guest base of a loaded module by file name (any case, path
 * ignored, ".dll"/".exe" optional). 0 when unknown. */
/* The engine asks for the game module by its project name ("P3.DLL"); this release
 * ships it as Sbz1\GameWorld.dll (P3.xrg: *DLL "GameWorld.dll"). */
static const struct { const char *asked; const char *module; } SREC_MODULE_ALIAS[] = {
  { "P3.DLL", "GameWorld.dll" },
};

uint32_t srec_module_base(const char *name) {
  for (unsigned i = 0; i < g_module_count; i++) {
    if (!g_loaded[i].mapped) continue;
    if (same_module(g_loaded[i].desc->file, name)) return g_loaded[i].base;
  }
  for (unsigned a = 0; a < sizeof SREC_MODULE_ALIAS / sizeof SREC_MODULE_ALIAS[0]; a++) {
    if (module_basename(name) && strcmp(module_basename(name),
                                       SREC_MODULE_ALIAS[a].asked) == 0) {
      for (unsigned i = 0; i < g_module_count; i++) {
        if (!g_loaded[i].mapped) continue;
        if (same_module(g_loaded[i].desc->file, SREC_MODULE_ALIAS[a].module)) {
          srec_logf("module_base(\"%s\") -> alias of %s (base %x)\n", name,
                    SREC_MODULE_ALIAS[a].module, (unsigned)g_loaded[i].base);
          return g_loaded[i].base;
        }
      }
    }
  }
  srec_logf("module_base(\"%s\") miss; table=%u name_ptr=%p\n", name,
            (unsigned)g_module_count, (const void *)name);
  for (unsigned i = 0; i < g_module_count; i++)
    srec_logf("   [%u] \"%s\" base=%x image=%x mapped=%d cmp=%d\n", i,
              g_loaded[i].desc->file, (unsigned)g_loaded[i].base,
              (unsigned)g_loaded[i].image_size, g_loaded[i].mapped,
              same_module(g_loaded[i].desc->file, name));
  return 0;
}

/* Guest address of an export of the module mapped at `base`. */
uint32_t srec_export_in_module(uint32_t base, const char *name) {
  for (unsigned i = 0; i < g_module_count; i++) {
    const srec_loaded_module *m = &g_loaded[i];
    if (!m->mapped || m->base != base) continue;
    for (unsigned k = 0; k < m->desc->export_count; k++) {
      const srec_export *e = &m->desc->exports[k];
      if (!e->name || !name) continue;
      if (strcmp(e->name, name) == 0) return m->base + e->rva;
    }
    return 0;
  }
  return 0;
}

/* Describe a loaded module for logging. */
const char *srec_module_name(uint32_t base) {
  for (unsigned i = 0; i < g_module_count; i++)
    if (g_loaded[i].mapped && g_loaded[i].base == base)
      return g_loaded[i].desc->file;
  return 0;
}


/* Unconditional module table dump, used when a Win32 module lookup fails. */
void srec_module_dump(void) {
  srec_logf("module table (%u entries):\n", (unsigned)g_module_count);
  for (unsigned i = 0; i < g_module_count; i++)
    srec_logf("   [%u] \"%s\" base=0x%x image=0x%x mapped=%d\n", i,
              g_loaded[i].desc->file, (unsigned)g_loaded[i].base,
              (unsigned)g_loaded[i].image_size, g_loaded[i].mapped);
}


/* Locate the IAT slot for an imported symbol (any module, by name). */
extern uint8_t *srec_guest_mem;

uint32_t srec_find_import_slot(const char *name) {
  /* Unknown: the loader binds imports through the thunk table, not through a name lookup,
   * so there is no honest answer here.  Callers must not report absence from this. */
  (void)name;
  return 0;
}


/* Size of a mapped module's image (0 when the base is unknown). */
uint32_t srec_module_image_size(uint32_t base) {
  for (unsigned i = 0; i < g_module_count; i++)
    if (g_loaded[i].mapped && g_loaded[i].base == base) return g_loaded[i].image_size;
  return 0;
}
