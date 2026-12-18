/* win_gl_ext.c -- guest-callable GL extension entry points for RndrGL.dll,
 * implemented on top of the port/gles compatibility layer (glc_*) and published
 * through the port/extthunk arena.
 *
 * Why every function here is a `void f(cpu_t *)`: the guest reaches an
 * extension through `call [eax]`, where eax came out of wglGetProcAddress.  The
 * dispatcher hands that call to the registered C function with the stdcall
 * frame still on the guest stack, so each shim reads its arguments with
 * extthunk_arg() and finishes with extthunk_stdcall_ret() (pop the arguments,
 * set cpu->pc to the return address) -- exactly the contract of the Win32 import
 * thunks in port/srec/out_gen/imports_gen.c.
 *
 * What is served, and why (see README.md for the full table):
 *   GL_EXT_compiled_vertex_array  glLockArraysEXT/glUnlockArraysEXT are pure
 *       hints -- a driver may ignore them and stay correct, which is what this
 *       layer does (arrays are re-read at every draw).  The plug-in gates this
 *       family on the two pointers alone, so this works today.
 *   GL_EXT_texture_compression_s3tc / GL_EXT_bgra need no entry point; the
 *       layer already decodes DXT in glTexImage2D and accepts GL_BGRA uploads.
 *   GL_ARB_multitexture            glActiveTextureARB and glMultiTexCoord*ARB
 *       are real (per-unit state exists), but glClientActiveTextureARB has no
 *       client-side counterpart in the layer, so a vertex-array path would
 *       sample unit 1 with unit 0's texture coordinates.  Experimental only.
 *   GL_EXT_secondary_color         glSecondaryColor3f*EXT are accepted and
 *       counted, but the layer's fixed-function shader has no secondary colour
 *       input, so nothing changes yet.  Experimental only.
 *   GL_EXT_fog_coord               glFogCoordfEXT is recorded in the state
 *       shadow (glc_st.cur_fog), glFogCoordPointerEXT is accepted; nothing
 *       consumes per-vertex fog yet.  Experimental only.
 *   GL_ARB_vertex_program, GL_ARB_texture_compression, GL_NV_*, GL_ATI_*: not
 *       served.  The plug-in requires *all* of their entry points non-NULL and
 *       the layer cannot honour them (no GLSL vertex-program variant, no 1D/3D
 *       compressed uploads, no register combiners).  Returning NULL is the
 *       honest answer: the renderer stays on its GL 1.1 fixed-function path.
 */
#include "win_gl_ext.h"
#include "extthunk.h"
#include "gl_compat.h"

/* the port's libc subset (see win32_internal.h); declared here so this file
 * needs no <string.h> and builds against either libc supplier */
void *memcpy(void *dst, const void *src, size_t n);
size_t strlen(const char *s);

/* ---------------------------------------------------------------------- */
/* Families and entry points                                              */
/* ---------------------------------------------------------------------- */
enum {
  XG_LOCK_ARRAYS = 1u << 0,
  XG_MULTITEX    = 1u << 1,
  XG_SEC_COLOR   = 1u << 2,
  XG_FOG_COORD   = 1u << 3,
  XG_WGL_STR     = 1u << 4
};

typedef struct winext_proc {
  const char *name;
  void (*fn)(cpu_t *cpu);
  unsigned group;
} winext_proc;

typedef struct winext_family {
  const char *name;      /* the name the renderer searches for              */
  unsigned group;        /* 0 = the extension needs no entry point at all   */
  int default_on;        /* served faithfully with the current layer        */
  int wgl;               /* belongs to the WGL string, not GL_EXTENSIONS    */
} winext_family;

/* Entry points in the exact spellings RndrGL.dll asks for (read out of the
 * shipped binary with tools/scan_rndrgl.py; order and case matter there). */
static void x_glActiveTextureARB(cpu_t *);
static void x_glClientActiveTextureARB(cpu_t *);
static void x_glMultiTexCoord2fARB(cpu_t *);
static void x_glMultiTexCoord2fvARB(cpu_t *);
static void x_glMultiTexCoord3fARB(cpu_t *);
static void x_glMultiTexCoord3fvARB(cpu_t *);
static void x_glMultiTexCoord4fARB(cpu_t *);
static void x_glMultiTexCoord4fvARB(cpu_t *);
static void x_glSecondaryColor3fEXT(cpu_t *);
static void x_glSecondaryColor3fvEXT(cpu_t *);
static void x_glSecondaryColorPointerEXT(cpu_t *);
static void x_glFogCoordfEXT(cpu_t *);
static void x_glFogCoordPointerEXT(cpu_t *);
static void x_glLockArraysEXT(cpu_t *);
static void x_glUnlockArraysEXT(cpu_t *);

static const winext_proc g_procs[] = {
  /* GL_EXT_compiled_vertex_array */
  { "glLockArraysEXT",            x_glLockArraysEXT,            XG_LOCK_ARRAYS },
  { "glUnlockArraysEXT",          x_glUnlockArraysEXT,          XG_LOCK_ARRAYS },
  /* GL_ARB_multitexture */
  { "glActiveTextureARB",         x_glActiveTextureARB,         XG_MULTITEX },
  { "glClientActiveTextureARB",   x_glClientActiveTextureARB,   XG_MULTITEX },
  { "glMultiTexCoord2fARB",       x_glMultiTexCoord2fARB,       XG_MULTITEX },
  { "glMultiTexCoord2fvARB",      x_glMultiTexCoord2fvARB,      XG_MULTITEX },
  { "glMultiTexCoord3fARB",       x_glMultiTexCoord3fARB,       XG_MULTITEX },
  { "glMultiTexCoord3fvARB",      x_glMultiTexCoord3fvARB,      XG_MULTITEX },
  { "glMultiTexCoord4fARB",       x_glMultiTexCoord4fARB,       XG_MULTITEX },
  { "glMultiTexCoord4fvARB",      x_glMultiTexCoord4fvARB,      XG_MULTITEX },
  /* GL_EXT_secondary_color */
  { "glSecondaryColor3fEXT",      x_glSecondaryColor3fEXT,      XG_SEC_COLOR },
  { "glSecondaryColor3fvEXT",     x_glSecondaryColor3fvEXT,     XG_SEC_COLOR },
  { "glSecondaryColorPointerEXT", x_glSecondaryColorPointerEXT, XG_SEC_COLOR },
  /* GL_EXT_fog_coord */
  { "glFogCoordfEXT",             x_glFogCoordfEXT,             XG_FOG_COORD },
  { "glFogCoordPointerEXT",       x_glFogCoordPointerEXT,       XG_FOG_COORD },
  /* WGL extension strings (resolved through wglGetProcAddress by the plug-in) */
  { "wglGetExtensionsStringEXT",  winext_win_wglGetExtensionsStringEXT, XG_WGL_STR },
  { "wglGetExtensionsStringARB",  winext_win_wglGetExtensionsStringARB, XG_WGL_STR }
};

#define WINEXT_PROC_COUNT (sizeof g_procs / sizeof g_procs[0])

static const winext_family g_families[] = {
  /*  name                                group           default  wgl */
  { "GL_EXT_texture_compression_s3tc",   0,                    1,   0 },
  { "GL_EXT_bgra",                       0,                    1,   0 },
  { "GL_EXT_compiled_vertex_array",      XG_LOCK_ARRAYS,       1,   0 },
  { "GL_ARB_multitexture",               XG_MULTITEX,          0,   0 },
  { "GL_EXT_secondary_color",            XG_SEC_COLOR,         0,   0 },
  { "GL_EXT_fog_coord",                  XG_FOG_COORD,         0,   0 },
  { "WGL_EXT_extensions_string",         XG_WGL_STR,           0,   1 }
};

#define WINEXT_FAMILY_COUNT (sizeof g_families / sizeof g_families[0])

/* ---------------------------------------------------------------------- */
/* State                                                                  */
/* ---------------------------------------------------------------------- */
static int g_profile = WINEXT_PROFILE_SAFE;
static int g_registered[WINEXT_PROC_COUNT];     /* 1 once the slot exists   */
static unsigned g_proc_count;
static unsigned g_lookups, g_misses;
static char g_last_miss[EXTTHUNK_NAME_MAX * 2];

static const uint8_t *g_bound_mem;              /* guest memory the strings
                                                 * were built against        */
static uint32_t g_bound_size;
static uint32_t g_gl_string;                    /* guest VAs (0 = failed)    */
static uint32_t g_wgl_string;
static int g_strings_built;                     /* host copies are current   */
static char g_gl_native[512];
static char g_wgl_native[128];

/* Client-side texture unit requested by glClientActiveTextureARB.  The layer
 * keeps one client texture-coordinate array, so this is recorded for
 * diagnostics (and for the day port/gles grows UV1 client arrays). */
static int g_client_unit;
static int g_warned_client_unit;
static int g_warned_no_arena;
static int g_warned_secondary;
static int g_warned_fog;
static unsigned g_secondary_calls, g_fog_calls;

/* ---------------------------------------------------------------------- */
/* Helpers                                                                */
/* ---------------------------------------------------------------------- */
static int winext_family_on(const winext_family *fam) {
  if (g_profile == WINEXT_PROFILE_EXPERIMENTAL) return 1;
  return fam->default_on;
}

/* 1 when the entry points of `group` may be registered. */
static int winext_group_enabled(unsigned group) {
  if (group == 0) return 0;                     /* no proc has group 0 */
  for (unsigned i = 0; i < WINEXT_FAMILY_COUNT; i++)
    if (g_families[i].group == group) return winext_family_on(&g_families[i]);
  return 0;
}/* 1 when every entry point of `group` is registered (an empty group is always
 * served: such an extension needs no proc). */
static int winext_group_served(unsigned group) {
  if (group == 0) return 1;
  for (unsigned i = 0; i < WINEXT_PROC_COUNT; i++) {
    if (g_procs[i].group != group) continue;
    if (!g_registered[i]) return 0;
  }
  return 1;
}

/* GL_TEXTURE0_ARB + n -> unit index, or -1 when out of range. */
static int winext_unit_index(uint32_t texenum, const char *who) {
  if (texenum < GL_TEXTURE0 || texenum >= GL_TEXTURE0 + GLC_MAX_TEXTURE_UNITS) {
    static int warn;
    glc_warn_once(&warn, "ext: %s(0x%X) out of range for %d texture units",
                  who, (unsigned)texenum, GLC_MAX_TEXTURE_UNITS);
    return -1;
  }
  return (int)(texenum - GL_TEXTURE0);
}

/* Read `n` floats from a guest pointer; 0 when the range is not readable. */
static int winext_read_floats(cpu_t *cpu, uint32_t addr, float *out,
                              unsigned n) {
  if (!extthunk_guest_range(cpu, addr, 4u * n)) return 0;
  memcpy(out, cpu->mem + addr, 4u * n);
  return 1;
}

static float winext_argf(cpu_t *cpu, unsigned index) {
  uint32_t bits = extthunk_arg(cpu, index);
  float f;
  memcpy(&f, &bits, 4);
  return f;
}

/* ---------------------------------------------------------------------- */
/* GL_EXT_compiled_vertex_array -- correct as no-ops                      */
/* ---------------------------------------------------------------------- */
/* glLockArraysEXT(first, count) promises that the client arrays will not be
 * modified while locked.  It is a hint: ignoring both calls is always correct,
 * and this layer re-reads the arrays at every draw (glc_draw_elements /
 * glc_draw_arrays).  Validating the arguments keeps a bad guest call visible in
 * the log instead of silently ignored. */
static void x_glLockArraysEXT(cpu_t *cpu) {
  int32_t first = extthunk_guest_load_i32(cpu, cpu->esp + 4u);
  int32_t count = extthunk_guest_load_i32(cpu, cpu->esp + 8u);
  if (first < 0 || count < 0) {
    static int warn;
    glc_warn_once(&warn, "ext: glLockArraysEXT(%d,%d) ignored (negative range)",
                  (int)first, (int)count);
  }
  extthunk_stdcall_ret(cpu, 2);
}

static void x_glUnlockArraysEXT(cpu_t *cpu) { extthunk_stdcall_ret(cpu, 0); }

/* ---------------------------------------------------------------------- */
/* GL_ARB_multitexture                                                    */
/* ---------------------------------------------------------------------- */
/* glActiveTextureARB is real: the layer keeps per-unit texture objects,
 * texture matrices, texenv and texgen state, and glc_multi_tex_coord2f()
 * selects a unit.  Only the *client array* half (glClientActiveTextureARB) has
 * no counterpart, which is why the family is experimental. */
static void x_glActiveTextureARB(cpu_t *cpu) {
  int unit = winext_unit_index(extthunk_arg(cpu, 0), "glActiveTextureARB");
  if (unit >= 0) glc_st.active_unit = unit;
  extthunk_stdcall_ret(cpu, 1);
}

static void x_glClientActiveTextureARB(cpu_t *cpu) {
  int unit = winext_unit_index(extthunk_arg(cpu, 0), "glClientActiveTextureARB");
  if (unit >= 0) {
    g_client_unit = unit;
    if (unit != 0)
      glc_warn_once(&g_warned_client_unit,
                    "ext: glClientActiveTextureARB(%d): the layer has one "
                    "client texcoord array, unit 1 keeps unit 0's UVs", unit);
  }
  extthunk_stdcall_ret(cpu, 1);
}

static void x_glMultiTexCoord2fARB(cpu_t *cpu) {
  int unit = winext_unit_index(extthunk_arg(cpu, 0), "glMultiTexCoord2fARB");
  float s = winext_argf(cpu, 1), t = winext_argf(cpu, 2);
  if (unit >= 0) glc_multi_tex_coord2f((uint32_t)unit, s, t);
  extthunk_stdcall_ret(cpu, 3);
}

static void x_glMultiTexCoord2fvARB(cpu_t *cpu) {
  int unit = winext_unit_index(extthunk_arg(cpu, 0), "glMultiTexCoord2fvARB");
  float v[2];
  if (unit >= 0 && winext_read_floats(cpu, extthunk_arg(cpu, 1), v, 2))
    glc_multi_tex_coord2f((uint32_t)unit, v[0], v[1]);
  extthunk_stdcall_ret(cpu, 2);
}

static void x_glMultiTexCoord3fARB(cpu_t *cpu) {
  int unit = winext_unit_index(extthunk_arg(cpu, 0), "glMultiTexCoord3fARB");
  float s = winext_argf(cpu, 1), t = winext_argf(cpu, 2);
  if (unit >= 0) glc_multi_tex_coord2f((uint32_t)unit, s, t);   /* r dropped */
  extthunk_stdcall_ret(cpu, 4);
}

static void x_glMultiTexCoord3fvARB(cpu_t *cpu) {
  int unit = winext_unit_index(extthunk_arg(cpu, 0), "glMultiTexCoord3fvARB");
  float v[3];
  if (unit >= 0 && winext_read_floats(cpu, extthunk_arg(cpu, 1), v, 3))
    glc_multi_tex_coord2f((uint32_t)unit, v[0], v[1]);
  extthunk_stdcall_ret(cpu, 2);
}

static void x_glMultiTexCoord4fARB(cpu_t *cpu) {
  int unit = winext_unit_index(extthunk_arg(cpu, 0), "glMultiTexCoord4fARB");
  float s = winext_argf(cpu, 1), t = winext_argf(cpu, 2);
  float q = winext_argf(cpu, 3);
  if (unit >= 0) {
    if (q != 0.0f && q != 1.0f) { s /= q; t /= q; }   /* q is divided out */
    glc_multi_tex_coord2f((uint32_t)unit, s, t);
  }
  extthunk_stdcall_ret(cpu, 4);
}

static void x_glMultiTexCoord4fvARB(cpu_t *cpu) {
  int unit = winext_unit_index(extthunk_arg(cpu, 0), "glMultiTexCoord4fvARB");
  float v[4];
  if (unit >= 0 && winext_read_floats(cpu, extthunk_arg(cpu, 1), v, 4)) {
    if (v[3] != 0.0f && v[3] != 1.0f)
      glc_multi_tex_coord2f((uint32_t)unit, v[0] / v[3], v[1] / v[3]);
    else
      glc_multi_tex_coord4fv((uint32_t)unit, v);
  }
  extthunk_stdcall_ret(cpu, 2);
}

/* ---------------------------------------------------------------------- */
/* GL_EXT_secondary_color -- recorded, not yet shaded                     */
/* ---------------------------------------------------------------------- */
/* The layer's fixed-function GLSL pair has no secondary colour input, and
 * adding one is a port/gles change (see README.md "What it would take").  The
 * entry points exist so the bridge is complete and measurable: they validate
 * their arguments and count calls, and the family is not advertised in the
 * default profile. */
static void x_glSecondaryColor3fEXT(cpu_t *cpu) {
  if (g_profile == WINEXT_PROFILE_SAFE)
    glc_warn_once(&g_warned_secondary,
                  "ext: glSecondaryColor3fEXT served but the layer does not "
                  "shade secondary colour");
  g_secondary_calls++;
  extthunk_stdcall_ret(cpu, 3);
}

static void x_glSecondaryColor3fvEXT(cpu_t *cpu) {
  float v[3];
  if (winext_read_floats(cpu, extthunk_arg(cpu, 0), v, 3)) g_secondary_calls++;
  extthunk_stdcall_ret(cpu, 1);
}

static void x_glSecondaryColorPointerEXT(cpu_t *cpu) {
  /* (size, type, stride, pointer): the guest array is not read; recorded. */
  g_secondary_calls++;
  extthunk_stdcall_ret(cpu, 4);
}

/* ---------------------------------------------------------------------- */
/* GL_EXT_fog_coord -- recorded, not yet shaded                           */
/* ---------------------------------------------------------------------- */
static void x_glFogCoordfEXT(cpu_t *cpu) {
  if (g_profile == WINEXT_PROFILE_SAFE)
    glc_warn_once(&g_warned_fog,
                  "ext: glFogCoordfEXT served but the layer does not consume "
                  "per-vertex fog");
  g_fog_calls++;
  glc_st.cur_fog = winext_argf(cpu, 0);
  extthunk_stdcall_ret(cpu, 1);
}

static void x_glFogCoordPointerEXT(cpu_t *cpu) {
  /* (type, stride, pointer): the guest array is not read; recorded. */
  g_fog_calls++;
  extthunk_stdcall_ret(cpu, 3);
}

/* ---------------------------------------------------------------------- */
/* WGL extension strings                                                  */
/* ---------------------------------------------------------------------- */
/* RndrGL.dll resolves "wglGetExtensionsStringEXT" and, when non-NULL, calls it
 * with NO arguments and stores the returned char* (disassembly at 0x1003A6C0
 * in RndrGL.dll; see README.md).  Popping zero arguments is therefore the
 * correct ABI for this guest -- popping the documented HDC would corrupt its
 * stack.  The family is experimental because a zero-argument call is only
 * correct for this plug-in. */
void winext_win_wglGetExtensionsStringEXT(cpu_t *cpu) {
  extthunk_stdcall_ret_val(cpu, 0, winext_wgl_extensions_string(cpu));
}

void winext_win_wglGetExtensionsStringARB(cpu_t *cpu) {
  extthunk_stdcall_ret_val(cpu, 1, winext_wgl_extensions_string(cpu));
}

/* ---------------------------------------------------------------------- */
/* Registration + extension strings                                       */
/* ---------------------------------------------------------------------- */
static void winext_build_string(char *dst, unsigned cap, int wgl) {
  unsigned n = 0;
  if (cap == 0) return;
  dst[0] = 0;
  for (unsigned f = 0; f < WINEXT_FAMILY_COUNT; f++) {
    const winext_family *fam = &g_families[f];
    unsigned len;
    if (fam->wgl != wgl) continue;
    if (!winext_family_on(fam)) continue;
    if (!winext_group_served(fam->group)) continue;      /* never lie */
    len = (unsigned)strlen(fam->name);
    if (n + len + 2 > cap) break;
    if (n) dst[n++] = ' ';
    for (unsigned i = 0; i < len; i++) dst[n++] = fam->name[i];
    dst[n] = 0;
  }
}

void winext_gl_set_profile(int profile) {
  g_profile = (profile == WINEXT_PROFILE_EXPERIMENTAL)
                  ? WINEXT_PROFILE_EXPERIMENTAL
                  : WINEXT_PROFILE_SAFE;
  /* Force the next init to register the newly enabled families and rebuild both
   * strings.  Procs that were already registered stay registered; that is inert
   * because the plug-in gates a family on the string. */
  g_bound_mem = 0;
  g_bound_size = 0;
  g_strings_built = 0;
}

int winext_gl_profile(void) { return g_profile; }

/* Register every enabled entry point (idempotent: extthunk_register() returns
 * the same address for a known name), then re-derive the served set from the
 * allocator itself, which is also what extthunk_reset() invalidates. */
static void winext_ensure_procs(void) {
  unsigned count = 0;
  for (unsigned i = 0; i < WINEXT_PROC_COUNT; i++) {
    if (winext_group_enabled(g_procs[i].group))
      (void)extthunk_register(g_procs[i].name, g_procs[i].fn);
    g_registered[i] = extthunk_lookup(g_procs[i].name) != 0;
    if (g_registered[i]) count++;
  }
  g_proc_count = count;
}

static void winext_ensure_strings(void) {
  if (g_strings_built) return;
  winext_ensure_procs();
  winext_build_string(g_gl_native, (unsigned)sizeof g_gl_native, 0);
  winext_build_string(g_wgl_native, (unsigned)sizeof g_wgl_native, 1);
  g_strings_built = 1;
}

void winext_gl_init(cpu_t *cpu) {
  if (!cpu || !cpu->mem) return;
  if (g_bound_mem == cpu->mem && g_bound_size == cpu->mem_size && g_gl_string &&
      g_wgl_string)
    return;                        /* same guest memory: guest copies are valid */
  winext_ensure_strings();

  /* Give both strings a permanent guest home (zeroed, bounds-checked). */
  g_gl_string = extthunk_guest_put(cpu, g_gl_native,
                                   (uint32_t)strlen(g_gl_native), 4);
  g_wgl_string = extthunk_guest_put(cpu, g_wgl_native,
                                    (uint32_t)strlen(g_wgl_native), 4);
  if (!g_gl_string || !g_wgl_string)
    glc_warn_once(&g_warned_no_arena,
                  "ext: no guest data arena for the extension strings "
                  "(glGetString(GL_EXTENSIONS) will not be served)");

  g_bound_mem = cpu->mem;
  g_bound_size = cpu->mem_size;

  glc_logf("ext: %u guest thunks in [0x%X,0x%X), profile %s; "
           "GL_EXTENSIONS=\"%s\"",
           g_proc_count, (unsigned)extthunk_base(), (unsigned)extthunk_end(),
           g_profile == WINEXT_PROFILE_EXPERIMENTAL ? "experimental" : "safe",
           g_gl_native);
}

uint32_t winext_gl_proc_address(cpu_t *cpu, const char *name) {
  uint32_t addr;
  winext_gl_init(cpu);
  if (!name || !name[0]) return 0;
  g_lookups++;
  addr = extthunk_lookup(name);
  if (!addr) {
    unsigned i = 0;
    g_misses++;
    for (; name[i] && i + 1 < sizeof g_last_miss; i++) g_last_miss[i] = name[i];
    g_last_miss[i] = 0;
  }
  return addr;
}

uint32_t winext_gl_extension_string(cpu_t *cpu) {
  winext_gl_init(cpu);
  return g_gl_string;
}

uint32_t winext_wgl_extensions_string(cpu_t *cpu) {
  winext_gl_init(cpu);
  return g_wgl_string;
}

/* Host-side views.  They build the strings on demand (no cpu needed: the arena
 * addresses are independent of guest memory), so a log line can print them
 * before the first guest call. */
const char *winext_gl_extension_string_native(void) {
  winext_ensure_strings();
  return g_gl_native;
}

const char *winext_wgl_extension_string_native(void) {
  winext_ensure_strings();
  return g_wgl_native;
}

unsigned winext_proc_count(void) { return g_proc_count; }
unsigned winext_lookup_misses(void) { return g_misses; }
const char *winext_last_miss(void) { return g_last_miss; }

/* ---------------------------------------------------------------------- */
/* stdcall shim for wglGetProcAddress                                     */
/* ---------------------------------------------------------------------- */
void winext_win_wglGetProcAddress(cpu_t *cpu) {
  char name[EXTTHUNK_NAME_MAX * 2];
  uint32_t addr = extthunk_arg(cpu, 0);
  winext_gl_init(cpu);
  name[0] = 0;
  extthunk_guest_string(cpu, addr, name, (uint32_t)sizeof name);
  extthunk_stdcall_ret_val(cpu, 1, winext_gl_proc_address(cpu, name));
}
