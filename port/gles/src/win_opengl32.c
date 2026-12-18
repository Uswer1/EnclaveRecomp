/* win_opengl32.c -- the 84 opengl32 entry points of RndrGL.dll, the 2 glu32
 * entry points, and d3d8!Direct3DCreate8, implemented on top of the GL
 * compatibility layer (port/gles/src/gl_*.c).
 *
 * These are the *only* GL-facing symbols generated code calls.  Each stub is a
 * stdcall frame: read the arguments at cpu->esp+4, translate whatever exceeds
 * a uint32 (doubles, which occupy two stack slots, and guest pointers), call
 * the glc_* function, and pop the frame with WRET/WEND.
 *
 * The inventory below is exactly port/win32/imports.json::modules.opengl32.
 * Every one of the 84 is reachable in RndrGL.dll (the fewest call sites are 1:
 * glFogf, glTexParameteri, glTexGeni, glTexGenfv, glPolygonMode, glLightfv,
 * glPushMatrix, glPopMatrix, glVertex2f, and the two glu32 entry points), so
 * none of them is dead weight.
 *
 * Headless: glc_* records state and drops draws when no EGL context is
 * current, so the whole game can boot and run its GL renderer with no display.
 */
#include "win32_internal.h"
#include "gl_compat.h"
#include "win_gl_ext.h"   /* port/extthunk: guest-callable GL extensions */

#define GLSTUB(name) void win_opengl32_##name(struct cpu *cpu)
#define GLUSTUB(name) void win_glu32_##name(struct cpu *cpu)

/* ---------------------------------------------------------------------- */
/* Shim plumbing                                                          */
/* ---------------------------------------------------------------------- */
static int g_shim_ready;
static uint32_t g_string_scratch;      /* guest VA of the glGetString buffer */
static int g_warn_no_scratch;
/* g_warn_proc only existed for the old wglGetProcAddress stub; the extension
 * bridge (port/extthunk) logs its own refusals. */

#ifdef __ANDROID__
extern void glc_gles_attach(void);
#endif

static void shim_log(void *user, const char *msg) {
  (void)user;
  win32_logf("gles: %s", msg);
}

/* ---------------------------------------------------------------------- */
/* HOST-ONLY diagnostic (temporary, task-6): trace glColor3f/glColor4f    */
/* calls that are not plain white, with the guest return address, so the  */
/* 2D/movie draw call site in RndrGL can be identified.  Enabled with     */
/* SREC_GL_COLOR_TRACE=1.  Compiled out of the Android build.             */
/* ---------------------------------------------------------------------- */
#if defined(_WIN32) && !defined(__ANDROID__)
extern __declspec(dllimport) unsigned long __stdcall GetEnvironmentVariableA(
    const char *, char *, unsigned long);
static int gltr_state = -1;
static unsigned gltr_count;
static int gltr_on(void) {
  if (gltr_state < 0) {
    char b[8];
    gltr_state = (GetEnvironmentVariableA("SREC_GL_COLOR_TRACE", b, sizeof b) &&
                  b[0] == '1') ? 1 : 0;
  }
  return gltr_state;
}
static void gltr_color(const char *what, cpu_t *cpu, uint32_t sp, float r,
                       float g, float b, float a) {
  unsigned ext[12], extoff[12];
  int next = 0, k;
  if (!gltr_on() || gltr_count >= 8000u) return;
  if (r > 0.999f && r < 1.001f && g > 0.999f && g < 1.001f &&
      b > 0.999f && b < 1.001f && a > 0.999f && a < 1.001f)
    return;
  /* Look up the stack for return addresses in the engine modules (outside
   * RndrGL) so the caller of the 2D/movie draw can be identified. */
  for (k = 0; k < 256 && next < 12; k++) {
    uint32_t v = g_ld32(cpu, sp + (uint32_t)(4 * k));
    if ((v >= 0x401000u && v < 0x478000u) ||
        (v >= 0x10001000u && v < 0x10140000u) ||
        (v >= 0x12001000u && v < 0x120b0000u) ||
        (v >= 0x14001000u && v < 0x14190000u) ||
        (v >= 0x16001000u && v < 0x16240000u) ||
        (v >= 0x18001000u && v < 0x181c0000u)) {
      ext[next] = v;
      extoff[next] = (unsigned)(4 * k);
      next++;
    }
  }
  gltr_count++;
  win32_logf("gltr #%u %s ret=%x rgb=%d,%d,%d a=%d", gltr_count, what,
             (unsigned)g_ld32(cpu, sp), (int)(r * 1000.0f),
             (int)(g * 1000.0f), (int)(b * 1000.0f), (int)(a * 1000.0f));
  for (k = 0; k < next; k++)
    win32_logf("gltr-stk #%u ext%d=%x@%x", gltr_count, k,
               (unsigned)ext[k], extoff[k]);
}
#endif

/* HOST-ONLY diagnostic (task-13 widescreen): the host harness is headless, so
 * the aspect-ratio decisions are read off the GL projection/viewport calls:
 * glViewport/glScissor show which rect the engine renders a pass into,
 * glFrustum shows the 3D projection (l/r/b/t -> aspect), gluOrtho2D the 2D
 * virtual screen.  Enabled with SREC_GL_VP_TRACE=1; compiled out on Android. */
#if defined(_WIN32) && !defined(__ANDROID__)
static int glvp_state = -1;
static unsigned glvp_view, glvp_scissor, glvp_frustum, glvp_ortho;
static unsigned glvp_proj, glvp_proj_changes, glvp_vp_changes;
static unsigned glvp_last_vp[4];
static int glvp_have_last_vp;
static float glvp_last_proj[2];
static int glvp_have_last_proj;
static int g_gl_matrix_mode;
static int glvp_on(void) {
  if (glvp_state < 0) {
    char b[8];
    glvp_state = (GetEnvironmentVariableA("SREC_GL_VP_TRACE", b, sizeof b) &&
                  b[0] == '1') ? 1 : 0;
  }
  return glvp_state;
}
/* Host-only: the app object sits at a deterministic host address (0x40097E30,
 * the same one the runtime's app probes use).  Dump the GUI/viewport rects
 * around it on every viewport argument change, so the pass that owns each
 * glViewport can be identified. */
static void glvp_dump_app(cpu_t *cpu) {
  static const unsigned offs[] = {0xcc, 0xd0, 0xd4, 0xd8, 0xdc, 0xe0, 0xe4,
                                  0xf0, 0xf4, 0xf8, 0xfc, 0x100, 0x104,
                                  0x108, 0x10c, 0x110, 0x114, 0x118, 0x208,
                                  0x20c, 0x210, 0x214, 0x218, 0x21c, 0x220};
  unsigned i;
  char buf[512];
  int n = 0;
  n += win32_format(buf + n, sizeof buf - (unsigned)n, "glvp-app:");
  for (i = 0; i < sizeof offs / sizeof offs[0] && n < 480; i++) {
    uint32_t v = 0;
    if (g_range(cpu, 0x40097E30u + offs[i], 4))
      v = g_ld32(cpu, 0x40097E30u + offs[i]);
    n += win32_format(buf + n, sizeof buf - (unsigned)n, " %x=%x", offs[i],
                      (unsigned)v);
  }
  win32_logf("%s", buf);
}
#else
static int glvp_on(void) { return 0; }
static unsigned glvp_view, glvp_scissor, glvp_frustum, glvp_ortho;
static unsigned glvp_proj, glvp_proj_changes, glvp_vp_changes;
static unsigned glvp_last_vp[4];
static int glvp_have_last_vp;
static float glvp_last_proj[2];
static int glvp_have_last_proj;
static int g_gl_matrix_mode;
static void glvp_dump_app(cpu_t *cpu) { (void)cpu; }
#endif

/* Register the GLES log sink as early as possible (library load) so the
 * texture diagnostics (texdiag:) capture the first uploads, not just the ones
 * after the first present. */
static void glc_early_log_ctor(void) __attribute__((constructor));
static void glc_early_log_ctor(void) { glc_set_log(shim_log, NULL); }

static void shim_ready(cpu_t *cpu) {
  if (!g_shim_ready) {
    g_shim_ready = 1;
    glc_init();
    glc_set_log(shim_log, NULL);
#ifdef __ANDROID__
    glc_gles_attach();
#endif
  }
  glc_set_guest_memory(cpu->mem, cpu->mem_size);
}

/* ---------------------------------------------------------------------- */
/* Diagnostic: GUI/font texture-source probe (SREC_GUI_PROBE=1)            */
/*                                                                         */
/* The engine's 2D GUI reaches this layer by two routes:                    */
/*   - CImageGL textures through glTexImage2D (font atlases, UI art), and   */
/*   - one-scanline blits through glDrawPixels(w, 1, GL_RGB, UBYTE, src),   */
/*     which is how CImageGL::DrawPalette/... put a clipped 2D image on     */
/*     screen.                                                              */
/* Both take a *guest* pixel pointer, so a broken palette/bit-depth/stride   */
/* conversion shows up here as "the source is a solid block" rather than as  */
/* a guest fault.  The probe prints dimensions, format, a checksum, the      */
/* source byte range, the number of distinct byte values and how many        */
/* distinct 32-bit words the samples contain (1 = a flat block), so one run  */
/* answers "is this real glyph data or a placeholder?".                     */
/*                                                                         */
/* Default off. On the host the environment variable SREC_GUI_PROBE=1 turns */
/* it on (host_main.c); the device build keeps it off.  SREC_GUI_PROBE_MAX   */
/* caps the number of printed uploads; the counters are kept regardless.     */
/* ---------------------------------------------------------------------- */
int srec_gui_probe;      /* SREC_GUI_PROBE: dump the first uploads          */
extern int srec_gui_fix; /* SREC_GUI_FIX (gl_texture.c): bind-creates repair */
unsigned srec_gui_tex_calls, srec_gui_sub_calls, srec_gui_copy_calls;
unsigned srec_gui_dp_calls;

/* Texture names this layer has issued (the probe correlates binds with them;
 * gl_texture.c owns the real table).  Bounded: only a diagnostic aid. */
static uint32_t gui_gen_ids[2048];
static unsigned gui_gen_n;
static uint32_t gui_del_ids[256];
static unsigned gui_del_n;
static uint32_t gui_bound_id;      /* id of the last glBindTexture, unit 0 */

static int gui_probe_known(uint32_t id) {
  unsigned i;
  for (i = 0; i < gui_gen_n; i++)
    if (gui_gen_ids[i] == id) return 1;
  return 0;
}

static int gui_probe_deleted(uint32_t id) {
  unsigned i;
  for (i = 0; i < gui_del_n; i++)
    if (gui_del_ids[i] == id) return 1;
  return 0;
}

#define SREC_GUI_PROBE_MAX 64
static unsigned gui_probe_reports;

static const char *gui_fmt_name(uint32_t f) {
  switch (f) {
    case 0x1900u: return "COLOR_INDEX";
    case 0x1906u: return "ALPHA";
    case 0x1907u: return "RGB";
    case 0x1908u: return "RGBA";
    case 0x1909u: return "LUMINANCE";
    case 0x190Au: return "LUMINANCE_ALPHA";
    case 0x80E0u: return "BGR";
    case 0x80E1u: return "BGRA";
    case 0x83F0u: return "DXT1";
    case 0x83F2u: return "DXT3";
    case 0x83F3u: return "DXT5";
    default: return "?";
  }
}

/* Format/dimension/checksum dump of one guest pixel source. */
static void gui_probe_dump(const char *what, cpu_t *cpu, uint32_t pc, int w,
                           int h, uint32_t internal, uint32_t fmt, uint32_t type,
                           uint32_t guest_addr, uint32_t bytes) {
  const uint8_t *p;
  uint32_t i, step, samples = 0;
  uint32_t hash = 2166136261u; /* FNV-1a */
  uint32_t words = 0, distinct_words = 1, last_word = 0;
  unsigned mn = 255u, mx = 0u, zeros = 0u, ffs = 0u, distinct = 0u;
  unsigned char seen[256];
  uint32_t first[4];
  if (!srec_gui_probe) return;
  if (gui_probe_reports >= SREC_GUI_PROBE_MAX) return;
  if (guest_addr == 0 || bytes == 0 || bytes > 8u * 1024u * 1024u) return;
  if (!g_range(cpu, guest_addr, bytes)) {
    win32_logf("gui-probe: %s pc=%x w=%d h=%d fmt=0x%x %s src=%x bytes=%u "
               "OUT-OF-RANGE", what, (unsigned)pc, w, h, (unsigned)fmt,
               gui_fmt_name(fmt), (unsigned)guest_addr, (unsigned)bytes);
    gui_probe_reports++;
    return;
  }
  p = cpu->mem + guest_addr;
  memset(seen, 0, sizeof seen);
  step = bytes > 262144u ? bytes / 262144u : 1u;
  for (i = 0; i < bytes; i += step) {
    unsigned b = p[i];
    hash = (hash ^ b) * 16777619u;
    if (b < mn) mn = b;
    if (b > mx) mx = b;
    if (b == 0u) zeros++;
    if (b == 255u) ffs++;
    if (!seen[b]) { seen[b] = 1; distinct++; }
  }
  /* Distinct 32-bit words over an evenly spaced sample: 1 == a flat block. */
  {
    uint32_t stride = bytes > 4096u ? bytes / 4096u : 4u;
    stride &= ~3u;
    if (stride < 4u) stride = 4u;
    for (i = 0; i + 4u <= bytes; i += stride) {
      uint32_t v;
      memcpy(&v, p + i, 4);
      if (words == 0u) { last_word = v; words = 1; }
      else if (v != last_word) { distinct_words++; last_word = v; }
      if (words >= 4096u) break;
      words++;
    }
  }
  memcpy(first, p, 16);
  gui_probe_reports++;
  win32_logf("gui-probe: %s #%u pc=%x w=%d h=%d ifmt=0x%x fmt=0x%x(%s) "
             "type=0x%x src=%x bytes=%u hash=%08x min=%u max=%u dv=%u zero=%u "
             "ff=%u w32=%u px0=%08x %08x %08x %08x bound=%u",
             what, gui_probe_reports, (unsigned)pc, w, h, (unsigned)internal,
             (unsigned)fmt, gui_fmt_name(fmt), (unsigned)type,
             (unsigned)guest_addr, (unsigned)bytes, hash, mn, mx, distinct,
             zeros, ffs, distinct_words, first[0], first[1], first[2], first[3],
             (unsigned)gui_bound_id);
}

static float wa_f(cpu_t *cpu, int n) {
  uint32_t bits = (uint32_t)g_ld32(cpu, cpu->esp + 4u + 4u * (uint32_t)n);
  float f;
  memcpy(&f, &bits, 4);
  return f;
}

/* A stdcall double argument occupies two 4-byte stack slots. `carg` counts
 * doubles, not slots. */
static double wa_d(cpu_t *cpu, int carg) {
  uint32_t lo = (uint32_t)g_ld32(cpu, cpu->esp + 4u + 8u * (uint32_t)carg);
  uint32_t hi = (uint32_t)g_ld32(cpu, cpu->esp + 8u + 8u * (uint32_t)carg);
  uint64_t bits = ((uint64_t)hi << 32) | (uint64_t)lo;
  double d;
  memcpy(&d, &bits, 8);
  return d;
}

/* Guest scratch buffer for returned strings (glGetString, gluErrorString). */
static uint32_t guest_scratch(cpu_t *cpu, uint32_t bytes) {
  if (g_string_scratch && bytes <= 4096) return g_string_scratch;
  g_string_scratch = win32_va_alloc(cpu, 0, 4096,
                                    MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
  if (!g_string_scratch)
    glc_warn_once(&g_warn_no_scratch, "no guest scratch memory for glGetString");
  return g_string_scratch;
}

/* ---------------------------------------------------------------------- */
/* Context management (WGL)                                               */
/* ---------------------------------------------------------------------- */
#define HGLRC_FAKE 0x00070001u

GLSTUB(wglCreateContext) {
  WIN_BEGIN(cpu);
  shim_ready(cpu);
  glc_context_activate(0);          /* a new RC is not current yet */
  WRET(cpu, 1, HGLRC_FAKE);
}

GLSTUB(wglMakeCurrent) {
  WIN_BEGIN(cpu);
  uint32_t hglrc = WA(cpu, 1);
  shim_ready(cpu);
  glc_context_activate(hglrc != 0);
  WRET(cpu, 2, TRUE);
}

GLSTUB(wglDeleteContext) {
  WIN_BEGIN(cpu);
  shim_ready(cpu);
  glc_context_activate(0);
  WRET(cpu, 1, TRUE);
}

/* Dynamic extension lookup, now backed by port/extthunk: every extension entry
 * point this layer can honour gets a real guest address (a run-time thunk the
 * dispatcher routes to the C shim), and anything it cannot honour still returns
 * NULL, which sends the renderer down its GL 1.1 fixed-function path.  The
 * extension list advertised by glGetString(GL_EXTENSIONS) is derived from the
 * same table, so the two halves always agree -- see port/extthunk/README.md. */
GLSTUB(wglGetProcAddress) {
  winext_win_wglGetProcAddress(cpu);
}

/* glGetString / glGetIntegerv / glGetFloatv return guest pointers. */
static uint32_t write_guest(cpu_t *cpu, uint32_t addr, const void *src,
                            uint32_t bytes) {
  uint8_t *p = (uint8_t *)g_ptr(cpu, addr);
  if (!p || !g_range(cpu, addr, bytes)) return 0;
  memcpy(p, src, bytes);
  return bytes;
}

/* ====================================================================== */
/* The 84 imported entry points                                           */
/* ====================================================================== */
GLSTUB(glGetTexEnviv) {
  WIN_BEGIN(cpu);
  int v = 0;
  shim_ready(cpu);
  if (glc_get_tex_enviv(WA(cpu, 0), WA(cpu, 1), &v) > 0)
    write_guest(cpu, WA(cpu, 2), &v, 4);
  WEND(cpu, 3);
}

GLSTUB(glTexEnvfv) {
  WIN_BEGIN(cpu);
  float v[4];
  uint32_t p = WA(cpu, 2);
  shim_ready(cpu);
  if (!g_range(cpu, p, 16)) { WEND(cpu, 3); return; }
  memcpy(v, cpu->mem + p, 16);
  glc_tex_envfv(WA(cpu, 0), WA(cpu, 1), v);
  WEND(cpu, 3);
}

GLSTUB(glTexEnvi) {
  WIN_BEGIN(cpu);
  shim_ready(cpu);
  glc_tex_envi(WA(cpu, 0), WA(cpu, 1), (int)WA(cpu, 2));
  WEND(cpu, 3);
}

GLSTUB(glTexEnvf) {
  WIN_BEGIN(cpu);
  shim_ready(cpu);
  glc_tex_envf(WA(cpu, 0), WA(cpu, 1), wa_f(cpu, 2));
  WEND(cpu, 3);
}

GLSTUB(glStencilFunc) {
  WIN_BEGIN(cpu);
  shim_ready(cpu);
  glc_stencil_func(WA(cpu, 0), (int)WA(cpu, 1), WA(cpu, 2));
  WEND(cpu, 3);
}

GLSTUB(glStencilOp) {
  WIN_BEGIN(cpu);
  shim_ready(cpu);
  glc_stencil_op(WA(cpu, 0), WA(cpu, 1), WA(cpu, 2));
  WEND(cpu, 3);
}

GLSTUB(glStencilMask) {
  WIN_BEGIN(cpu);
  shim_ready(cpu);
  glc_stencil_mask(WA(cpu, 0));
  WEND(cpu, 1);
}

GLSTUB(glFogf) {
  WIN_BEGIN(cpu);
  shim_ready(cpu);
  glc_fogf(WA(cpu, 0), wa_f(cpu, 1));
  WEND(cpu, 2);
}

GLSTUB(glFogi) {
  WIN_BEGIN(cpu);
  shim_ready(cpu);
  glc_fogi(WA(cpu, 0), (int)WA(cpu, 1));
  WEND(cpu, 2);
}

GLSTUB(glFogiv) {
  WIN_BEGIN(cpu);
  int v[4];
  uint32_t p = WA(cpu, 1);
  shim_ready(cpu);
  if (!g_range(cpu, p, 16)) { WEND(cpu, 2); return; }
  memcpy(v, cpu->mem + p, 16);
  glc_fogiv(WA(cpu, 0), v);
  WEND(cpu, 2);
}

GLSTUB(glAlphaFunc) {
  WIN_BEGIN(cpu);
  shim_ready(cpu);
  glc_alpha_func(WA(cpu, 0), wa_f(cpu, 1));
  WEND(cpu, 2);
}

GLSTUB(glBlendFunc) {
  WIN_BEGIN(cpu);
  shim_ready(cpu);
  glc_blend_func(WA(cpu, 0), WA(cpu, 1));
  WEND(cpu, 2);
}

GLSTUB(glColorMask) {
  WIN_BEGIN(cpu);
  shim_ready(cpu);
  glc_color_mask((int)WA(cpu, 0), (int)WA(cpu, 1), (int)WA(cpu, 2),
                 (int)WA(cpu, 3));
  WEND(cpu, 4);
}

GLSTUB(glClear) {
  WIN_BEGIN(cpu);
  shim_ready(cpu);
  glc_clear(WA(cpu, 0));
  WEND(cpu, 1);
}

GLSTUB(glClearStencil) {
  WIN_BEGIN(cpu);
  shim_ready(cpu);
  glc_clear_stencil((int)WA(cpu, 0));
  WEND(cpu, 1);
}

GLSTUB(glClearColor) {
  WIN_BEGIN(cpu);
  shim_ready(cpu);
  glc_clear_color(wa_f(cpu, 0), wa_f(cpu, 1), wa_f(cpu, 2), wa_f(cpu, 3));
  WEND(cpu, 4);
}

GLSTUB(glClearDepth) {
  WIN_BEGIN(cpu);
  shim_ready(cpu);
  glc_clear_depth((float)wa_d(cpu, 0));
  WEND(cpu, 2);                       /* a double is two stack slots */
}

GLSTUB(glGetError) {
  WIN_BEGIN(cpu);
  shim_ready(cpu);
  WRET(cpu, 0, (uint32_t)glc_get_error());
}

GLSTUB(glDepthMask) {
  WIN_BEGIN(cpu);
  shim_ready(cpu);
  glc_depth_mask((int)WA(cpu, 0));
  WEND(cpu, 1);
}

GLSTUB(glTranslatef) {
  WIN_BEGIN(cpu);
  shim_ready(cpu);
  glc_translatef(wa_f(cpu, 0), wa_f(cpu, 1), wa_f(cpu, 2));
  WEND(cpu, 3);
}

GLSTUB(glLoadIdentity) {
  WIN_BEGIN(cpu);
  shim_ready(cpu);
  glc_load_identity();
  WEND(cpu, 0);
}

GLSTUB(glMatrixMode) {
  WIN_BEGIN(cpu);
  shim_ready(cpu);
  g_gl_matrix_mode = (int)WA(cpu, 0);
  glc_matrix_mode(WA(cpu, 0));
  WEND(cpu, 1);
}

GLSTUB(glViewport) {
  WIN_BEGIN(cpu);
  shim_ready(cpu);
  if (glvp_on() && glvp_view < 30000u) {
    unsigned x = (unsigned)WA(cpu, 0), y = (unsigned)WA(cpu, 1);
    unsigned w = (unsigned)WA(cpu, 2), h = (unsigned)WA(cpu, 3);
    glvp_view++;
    win32_logf("glvp vp=%u,%u,%u,%u #%u", x, y, w, h, glvp_view);
    if (!glvp_have_last_vp || glvp_last_vp[0] != x || glvp_last_vp[1] != y ||
        glvp_last_vp[2] != w || glvp_last_vp[3] != h) {
      glvp_have_last_vp = 1;
      glvp_last_vp[0] = x; glvp_last_vp[1] = y;
      glvp_last_vp[2] = w; glvp_last_vp[3] = h;
      if (glvp_vp_changes < 80u) {
        glvp_vp_changes++;
        glvp_dump_app(cpu);
      }
    }
  }
  glc_viewport((int)WA(cpu, 0), (int)WA(cpu, 1), (int)WA(cpu, 2),
               (int)WA(cpu, 3));
  WEND(cpu, 4);
}

GLSTUB(glShadeModel) {
  WIN_BEGIN(cpu);
  shim_ready(cpu);
  glc_shade_model(WA(cpu, 0));
  WEND(cpu, 1);
}

/* TEMPORARY perf counters (host probes): draw dispatches, state changes,
 * texture upload bytes.  Approximate: bytes = w*h*4 per glTexImage2D. */
unsigned srec_gl_draws, srec_gl_states, srec_gl_tex_calls, srec_gl_tex_bytes;
unsigned srec_gl_indices;   /* total glDrawElements indices */

GLSTUB(glEnable) {
  WIN_BEGIN(cpu);
  srec_gl_states++;
  shim_ready(cpu);
  glc_enable(WA(cpu, 0));
  WEND(cpu, 1);
}

GLSTUB(glDisable) {
  WIN_BEGIN(cpu);
  shim_ready(cpu);
  glc_disable(WA(cpu, 0));
  WEND(cpu, 1);
}

GLSTUB(glDepthFunc) {
  WIN_BEGIN(cpu);
  shim_ready(cpu);
  glc_depth_func(WA(cpu, 0));
  WEND(cpu, 1);
}

GLSTUB(glFrontFace) {
  WIN_BEGIN(cpu);
  shim_ready(cpu);
  glc_front_face(WA(cpu, 0));
  WEND(cpu, 1);
}

GLSTUB(glCullFace) {
  WIN_BEGIN(cpu);
  shim_ready(cpu);
  glc_cull_face(WA(cpu, 0));
  WEND(cpu, 1);
}

GLSTUB(glFrustum) {
  WIN_BEGIN(cpu);
  double l, r, b, t, n, f;
  shim_ready(cpu);
  l = wa_d(cpu, 0); r = wa_d(cpu, 1); b = wa_d(cpu, 2);
  t = wa_d(cpu, 3); n = wa_d(cpu, 4); f = wa_d(cpu, 5);
  if (glvp_on() && glvp_frustum < 400u) {
    glvp_frustum++;
    win32_logf("glvp #%u glFrustum l=%d r=%d b=%d t=%d n=%d f=%d"
               " aspect_x1000=%d caller=%x",
               glvp_frustum, (int)(l * 1000.0), (int)(r * 1000.0),
               (int)(b * 1000.0), (int)(t * 1000.0), (int)(n * 1000.0),
               (int)(f * 1000.0),
               (t > b) ? (int)(((r - l) / (t - b)) * 1000.0) : 0,
               g_ld32(cpu, win_sp_));
  }
  glc_frustum(l, r, b, t, n, f);
  WEND(cpu, 12);
}

GLSTUB(glPushMatrix) {
  WIN_BEGIN(cpu);
  shim_ready(cpu);
  glc_push_matrix();
  WEND(cpu, 0);
}

GLSTUB(glPopMatrix) {
  WIN_BEGIN(cpu);
  shim_ready(cpu);
  glc_pop_matrix();
  WEND(cpu, 0);
}

GLSTUB(glLoadMatrixf) {
  WIN_BEGIN(cpu);
  float m[16];
  uint32_t p = WA(cpu, 0);
  shim_ready(cpu);
  if (!g_range(cpu, p, 64)) { WEND(cpu, 1); return; }
  memcpy(m, cpu->mem + p, 64);
  if (glvp_on() && g_gl_matrix_mode == 0x1701 /*GL_PROJECTION*/) {
    glvp_proj++;
    if (!glvp_have_last_proj || glvp_last_proj[0] != m[0] ||
        glvp_last_proj[1] != m[5]) {
      glvp_have_last_proj = 1;
      glvp_last_proj[0] = m[0]; glvp_last_proj[1] = m[5];
      if (glvp_proj_changes < 40u) {
        uint32_t b0 = 0, b5 = 0;
        memcpy(&b0, &m[0], 4);
        memcpy(&b5, &m[5], 4);
        glvp_proj_changes++;
        win32_logf("glvp-proj #%u vp=%u,%u,%u,%u m0=%x m5=%x m10=%x m11=%x "
                   "m14=%x m15=%x m0x1e6=%d m5x1e6=%d m5_over_m0_x1000=%d",
                   glvp_proj, glvp_last_vp[0], glvp_last_vp[1],
                   glvp_last_vp[2], glvp_last_vp[3],
                   (unsigned)b0, (unsigned)b5,
                   (unsigned)(*(uint32_t *)&m[10]),
                   (unsigned)(*(uint32_t *)&m[11]),
                   (unsigned)(*(uint32_t *)&m[14]),
                   (unsigned)(*(uint32_t *)&m[15]),
                   (int)(m[0] * 1000000.0f), (int)(m[5] * 1000000.0f),
                   (m[0] != 0.0f) ? (int)((m[5] / m[0]) * 1000.0f) : 0);
      }
    }
  }
  glc_load_matrixf(m);
  WEND(cpu, 1);
}

GLSTUB(glMultMatrixf) {
  WIN_BEGIN(cpu);
  float m[16];
  uint32_t p = WA(cpu, 0);
  shim_ready(cpu);
  if (!g_range(cpu, p, 64)) { WEND(cpu, 1); return; }
  memcpy(m, cpu->mem + p, 64);
  glc_mult_matrixf(m);
  WEND(cpu, 1);
}

GLSTUB(glRotatef) {
  WIN_BEGIN(cpu);
  shim_ready(cpu);
  glc_rotatef(wa_f(cpu, 0), wa_f(cpu, 1), wa_f(cpu, 2), wa_f(cpu, 3));
  WEND(cpu, 4);
}

GLSTUB(glScalef) {
  WIN_BEGIN(cpu);
  shim_ready(cpu);
  glc_scalef(wa_f(cpu, 0), wa_f(cpu, 1), wa_f(cpu, 2));
  WEND(cpu, 3);
}

GLSTUB(glOrtho) {
  WIN_BEGIN(cpu);
  double l, r, b, t, n, f;
  shim_ready(cpu);
  l = wa_d(cpu, 0); r = wa_d(cpu, 1); b = wa_d(cpu, 2);
  t = wa_d(cpu, 3); n = wa_d(cpu, 4); f = wa_d(cpu, 5);
  glc_ortho(l, r, b, t, n, f);
  WEND(cpu, 12);
}

/* ---- immediate mode ---- */
GLSTUB(glBegin) {
  WIN_BEGIN(cpu);
  shim_ready(cpu);
  glc_begin(WA(cpu, 0));
  WEND(cpu, 1);
}

GLSTUB(glEnd) {
  WIN_BEGIN(cpu);
  shim_ready(cpu);
  glc_end();
  WEND(cpu, 0);
}

GLSTUB(glVertex2f) {
  WIN_BEGIN(cpu);
  shim_ready(cpu);
  glc_vertex2f(wa_f(cpu, 0), wa_f(cpu, 1));
  WEND(cpu, 2);
}

GLSTUB(glVertex3f) {
  WIN_BEGIN(cpu);
  shim_ready(cpu);
  glc_vertex3f(wa_f(cpu, 0), wa_f(cpu, 1), wa_f(cpu, 2));
  WEND(cpu, 3);
}

GLSTUB(glVertex3fv) {
  WIN_BEGIN(cpu);
  float v[3];
  uint32_t p = WA(cpu, 0);
  shim_ready(cpu);
  if (!g_range(cpu, p, 12)) { WEND(cpu, 1); return; }
  memcpy(v, cpu->mem + p, 12);
  glc_vertex3f(v[0], v[1], v[2]);
  WEND(cpu, 1);
}

GLSTUB(glNormal3fv) {
  WIN_BEGIN(cpu);
  float v[3];
  uint32_t p = WA(cpu, 0);
  shim_ready(cpu);
  if (!g_range(cpu, p, 12)) { WEND(cpu, 1); return; }
  memcpy(v, cpu->mem + p, 12);
  glc_normal3f(v[0], v[1], v[2]);
  WEND(cpu, 1);
}

GLSTUB(glColor3f) {
  WIN_BEGIN(cpu);
  shim_ready(cpu);
#if defined(_WIN32) && !defined(__ANDROID__)
  gltr_color("color3f", cpu, win_sp_, wa_f(cpu, 0), wa_f(cpu, 1),
             wa_f(cpu, 2), 1.0f);
#endif
  glc_color3f(wa_f(cpu, 0), wa_f(cpu, 1), wa_f(cpu, 2));
  WEND(cpu, 3);
}

GLSTUB(glColor4f) {
  WIN_BEGIN(cpu);
  shim_ready(cpu);
#if defined(_WIN32) && !defined(__ANDROID__)
  gltr_color("color4f", cpu, win_sp_, wa_f(cpu, 0), wa_f(cpu, 1),
             wa_f(cpu, 2), wa_f(cpu, 3));
#endif
  glc_color4f(wa_f(cpu, 0), wa_f(cpu, 1), wa_f(cpu, 2), wa_f(cpu, 3));
  WEND(cpu, 4);
}

GLSTUB(glTexCoord2f) {
  WIN_BEGIN(cpu);
  shim_ready(cpu);
  glc_tex_coord2f(wa_f(cpu, 0), wa_f(cpu, 1));
  WEND(cpu, 2);
}

GLSTUB(glTexCoord2fv) {
  WIN_BEGIN(cpu);
  float v[2];
  uint32_t p = WA(cpu, 0);
  shim_ready(cpu);
  if (!g_range(cpu, p, 8)) { WEND(cpu, 1); return; }
  memcpy(v, cpu->mem + p, 8);
  glc_tex_coord2f(v[0], v[1]);
  WEND(cpu, 1);
}

GLSTUB(glTexCoord3fv) {
  WIN_BEGIN(cpu);
  float v[3];
  uint32_t p = WA(cpu, 0);
  shim_ready(cpu);
  if (!g_range(cpu, p, 12)) { WEND(cpu, 1); return; }
  memcpy(v, cpu->mem + p, 12);
  glc_tex_coord3fv(v);
  WEND(cpu, 1);
}

GLSTUB(glTexCoord4fv) {
  WIN_BEGIN(cpu);
  float v[4];
  uint32_t p = WA(cpu, 0);
  shim_ready(cpu);
  if (!g_range(cpu, p, 16)) { WEND(cpu, 1); return; }
  memcpy(v, cpu->mem + p, 16);
  glc_tex_coord4fv(v);
  WEND(cpu, 1);
}

/* ---- client vertex arrays ---- */
GLSTUB(glEnableClientState) {
  WIN_BEGIN(cpu);
  srec_gl_states++;
  shim_ready(cpu);
  glc_client_state(WA(cpu, 0), 1);
  WEND(cpu, 1);
}

GLSTUB(glDisableClientState) {
  WIN_BEGIN(cpu);
  shim_ready(cpu);
  glc_client_state(WA(cpu, 0), 0);
  WEND(cpu, 1);
}

GLSTUB(glVertexPointer) {
  WIN_BEGIN(cpu);
  shim_ready(cpu);
  glc_vertex_pointer((int)WA(cpu, 0), WA(cpu, 1), (int)WA(cpu, 2), WA(cpu, 3));
  WEND(cpu, 4);
}

GLSTUB(glNormalPointer) {
  WIN_BEGIN(cpu);
  shim_ready(cpu);
  glc_normal_pointer(WA(cpu, 0), (int)WA(cpu, 1), WA(cpu, 2));
  WEND(cpu, 3);
}

GLSTUB(glColorPointer) {
  WIN_BEGIN(cpu);
  shim_ready(cpu);
  glc_color_pointer((int)WA(cpu, 0), WA(cpu, 1), (int)WA(cpu, 2), WA(cpu, 3));
  WEND(cpu, 4);
}

GLSTUB(glTexCoordPointer) {
  WIN_BEGIN(cpu);
  shim_ready(cpu);
  glc_tex_coord_pointer((int)WA(cpu, 0), WA(cpu, 1), (int)WA(cpu, 2), WA(cpu, 3));
  WEND(cpu, 4);
}

GLSTUB(glDrawElements) {
  WIN_BEGIN(cpu);
  srec_gl_draws++;
  srec_gl_indices += (unsigned)(int)WA(cpu, 1);
  shim_ready(cpu);
  glc_draw_elements(WA(cpu, 0), (int)WA(cpu, 1), WA(cpu, 2), WA(cpu, 3));
  WEND(cpu, 4);
}

GLSTUB(glDrawArrays) {
  WIN_BEGIN(cpu);
  shim_ready(cpu);
  glc_draw_arrays(WA(cpu, 0), (int)WA(cpu, 1), (int)WA(cpu, 2));
  WEND(cpu, 3);
}

/* ---- display lists ---- */
GLSTUB(glNewList) {
  WIN_BEGIN(cpu);
  shim_ready(cpu);
  glc_new_list(WA(cpu, 0), WA(cpu, 1));
  WEND(cpu, 2);
}

GLSTUB(glEndList) {
  WIN_BEGIN(cpu);
  shim_ready(cpu);
  glc_end_list();
  WEND(cpu, 0);
}

GLSTUB(glCallList) {
  WIN_BEGIN(cpu);
  shim_ready(cpu);
  glc_call_list(WA(cpu, 0));
  WEND(cpu, 1);
}

/* ---- attribute stack ---- */
GLSTUB(glPushAttrib) {
  WIN_BEGIN(cpu);
  shim_ready(cpu);
  glc_push_attrib(WA(cpu, 0));
  WEND(cpu, 1);
}

GLSTUB(glPopAttrib) {
  WIN_BEGIN(cpu);
  shim_ready(cpu);
  glc_pop_attrib();
  WEND(cpu, 0);
}

/* ---- textures ---- */
GLSTUB(glGenTextures) {
  WIN_BEGIN(cpu);
  uint32_t ids[64];
  uint32_t n = WA(cpu, 0), p = WA(cpu, 1);
  int i;
  shim_ready(cpu);
  if ((int)n <= 0) { WEND(cpu, 2); return; }
  if (n > 64) n = 64;
  glc_gen_textures((int)n, ids);
  if (g_range(cpu, p, n * 4)) {
    for (i = 0; i < (int)n; i++) g_st32(cpu, p + (uint32_t)i * 4, ids[i]);
  }
  if (srec_gui_probe) {
    static unsigned gen_reports;
    unsigned k;
    for (k = 0; k < n && gui_gen_n < sizeof gui_gen_ids / sizeof gui_gen_ids[0];
         k++)
      gui_gen_ids[gui_gen_n++] = ids[k];
    if (gen_reports < 40u) {
      gen_reports++;
      win32_logf("gui-probe: gen #%u pc=%x n=%u ids=[%u %u %u %u]", gen_reports,
                 (unsigned)g_ld32(cpu, win_sp_), (unsigned)n, (unsigned)ids[0],
                 (unsigned)ids[n > 1 ? 1 : 0], (unsigned)ids[n > 2 ? 2 : 0],
                 (unsigned)ids[n > 3 ? 3 : 0]);
    }
  }
  WEND(cpu, 2);
}

GLSTUB(glDeleteTextures) {
  WIN_BEGIN(cpu);
  uint32_t ids[64];
  uint32_t n = WA(cpu, 0), p = WA(cpu, 1);
  int i;
  shim_ready(cpu);
  if ((int)n <= 0) { WEND(cpu, 2); return; }
  if (n > 64) n = 64;
  if (!g_range(cpu, p, n * 4)) { WEND(cpu, 2); return; }
  for (i = 0; i < (int)n; i++) ids[i] = g_ld32(cpu, p + (uint32_t)i * 4);
  if (srec_gui_probe) {
    static unsigned del_reports;
    unsigned k;
    for (k = 0; k < n && gui_del_n < sizeof gui_del_ids / sizeof gui_del_ids[0];
         k++)
      gui_del_ids[gui_del_n++] = ids[k];
    if (del_reports < 30u) {
      del_reports++;
      win32_logf("gui-probe: del #%u pc=%x n=%u ids=[%u %u %u %u]", del_reports,
                 (unsigned)g_ld32(cpu, win_sp_), (unsigned)n, (unsigned)ids[0],
                 (unsigned)ids[n > 1 ? 1 : 0], (unsigned)ids[n > 2 ? 2 : 0],
                 (unsigned)ids[n > 3 ? 3 : 0]);
    }
  }
  glc_delete_textures((int)n, ids);
  WEND(cpu, 2);
}

GLSTUB(glBindTexture) {
  WIN_BEGIN(cpu);
  shim_ready(cpu);
  if (srec_gui_probe) {
    static unsigned bind_reports;
    uint32_t bid = WA(cpu, 1);
    if (bind_reports < 60u && bid != 0u && !gui_probe_known(bid)) {
      bind_reports++;
      win32_logf("gui-probe: bind #%u pc=%x target=0x%x id=%u known=0 deleted=%d",
                 bind_reports, (unsigned)g_ld32(cpu, win_sp_), (unsigned)WA(cpu, 0),
                 (unsigned)bid, gui_probe_deleted(bid));
    }
  }
  glc_bind_texture(WA(cpu, 0), WA(cpu, 1));
  if (WA(cpu, 0) == 0xDE1u) gui_bound_id = WA(cpu, 1);
  WEND(cpu, 2);
}

GLSTUB(glTexParameteri) {
  WIN_BEGIN(cpu);
  shim_ready(cpu);
  glc_tex_parameteri(WA(cpu, 0), WA(cpu, 1), (int)WA(cpu, 2));
  WEND(cpu, 3);
}

GLSTUB(glTexParameterf) {
  WIN_BEGIN(cpu);
  shim_ready(cpu);
  glc_tex_parameterf(WA(cpu, 0), WA(cpu, 1), wa_f(cpu, 2));
  WEND(cpu, 3);
}

GLSTUB(glTexParameterfv) {
  WIN_BEGIN(cpu);
  float v[4];
  uint32_t p = WA(cpu, 2);
  shim_ready(cpu);
  if (!g_range(cpu, p, 16)) { WEND(cpu, 3); return; }
  memcpy(v, cpu->mem + p, 16);
  glc_tex_parameterfv(WA(cpu, 0), WA(cpu, 1), v);
  WEND(cpu, 3);
}

GLSTUB(glTexImage2D) {
  WIN_BEGIN(cpu);
  srec_gl_tex_calls++;
  srec_gl_tex_bytes += (unsigned)(WA(cpu, 3) * WA(cpu, 4) * 4u);
  shim_ready(cpu);
  srec_gui_tex_calls++;
  if (srec_gui_probe) {
    int gpw = (int)WA(cpu, 3), gph = (int)WA(cpu, 4);
    uint32_t gpbytes = 0;
    if (gpw > 0 && gph > 0)
      gpbytes = glc_texture_source_bytes(WA(cpu, 6), WA(cpu, 7), gpw, gph);
    gui_probe_dump("tex", cpu, (uint32_t)g_ld32(cpu, win_sp_), gpw, gph,
                   WA(cpu, 2), WA(cpu, 6), WA(cpu, 7), WA(cpu, 8), gpbytes);
  }
  glc_tex_image_2d(WA(cpu, 0), (int)WA(cpu, 1), WA(cpu, 2), (int)WA(cpu, 3),
                   (int)WA(cpu, 4), (int)WA(cpu, 5), WA(cpu, 6), WA(cpu, 7),
                   WA(cpu, 8));
  WEND(cpu, 9);
}

GLSTUB(glTexSubImage2D) {
  WIN_BEGIN(cpu);
  shim_ready(cpu);
  srec_gui_sub_calls++;
  if (srec_gui_probe) {
    int gpw = (int)WA(cpu, 4), gph = (int)WA(cpu, 5);
    uint32_t gpbytes = 0;
    if (gpw > 0 && gph > 0)
      gpbytes = glc_texture_source_bytes(WA(cpu, 6), WA(cpu, 7), gpw, gph);
    gui_probe_dump("sub", cpu, (uint32_t)g_ld32(cpu, win_sp_), gpw, gph, 0u,
                   WA(cpu, 6), WA(cpu, 7), WA(cpu, 8), gpbytes);
  }
  glc_tex_sub_image_2d(WA(cpu, 0), (int)WA(cpu, 1), (int)WA(cpu, 2),
                       (int)WA(cpu, 3), (int)WA(cpu, 4), (int)WA(cpu, 5),
                       WA(cpu, 6), WA(cpu, 7), WA(cpu, 8));
  WEND(cpu, 9);
}

GLSTUB(glCopyTexImage2D) {
  WIN_BEGIN(cpu);
  shim_ready(cpu);
  srec_gui_copy_calls++;
  glc_copy_tex_image_2d(WA(cpu, 0), (int)WA(cpu, 1), WA(cpu, 2), (int)WA(cpu, 3),
                        (int)WA(cpu, 4), (int)WA(cpu, 5), (int)WA(cpu, 6),
                        (int)WA(cpu, 7));
  WEND(cpu, 8);
}

GLSTUB(glCopyTexSubImage2D) {
  WIN_BEGIN(cpu);
  shim_ready(cpu);
  glc_copy_tex_sub_image_2d(WA(cpu, 0), (int)WA(cpu, 1), (int)WA(cpu, 2),
                            (int)WA(cpu, 3), (int)WA(cpu, 4), (int)WA(cpu, 5),
                            (int)WA(cpu, 6), (int)WA(cpu, 7));
  WEND(cpu, 8);
}

GLSTUB(glGetTexLevelParameteriv) {
  WIN_BEGIN(cpu);
  int v = 0;
  shim_ready(cpu);
  if (glc_get_tex_level_parameteriv(WA(cpu, 0), (int)WA(cpu, 1), WA(cpu, 2),
                                    &v) > 0)
    write_guest(cpu, WA(cpu, 3), &v, 4);
  WEND(cpu, 4);
}

/* ---- lighting / material / fog / texgen ---- */
GLSTUB(glLightf) {
  WIN_BEGIN(cpu);
  shim_ready(cpu);
  glc_lightf(WA(cpu, 0), WA(cpu, 1), wa_f(cpu, 2));
  WEND(cpu, 3);
}

GLSTUB(glLightfv) {
  WIN_BEGIN(cpu);
  float v[4];
  uint32_t p = WA(cpu, 2);
  shim_ready(cpu);
  if (!g_range(cpu, p, 16)) { WEND(cpu, 3); return; }
  memcpy(v, cpu->mem + p, 16);
  glc_lightfv(WA(cpu, 0), WA(cpu, 1), v);
  WEND(cpu, 3);
}

GLSTUB(glLightModelfv) {
  WIN_BEGIN(cpu);
  float v[4];
  uint32_t p = WA(cpu, 1);
  shim_ready(cpu);
  if (!g_range(cpu, p, 16)) { WEND(cpu, 2); return; }
  memcpy(v, cpu->mem + p, 16);
  glc_light_modelfv(WA(cpu, 0), v);
  WEND(cpu, 2);
}

GLSTUB(glMaterialfv) {
  WIN_BEGIN(cpu);
  float v[4];
  uint32_t p = WA(cpu, 2);
  shim_ready(cpu);
  if (!g_range(cpu, p, 16)) { WEND(cpu, 3); return; }
  memcpy(v, cpu->mem + p, 16);
  glc_materialfv(WA(cpu, 0), WA(cpu, 1), v);
  WEND(cpu, 3);
}

GLSTUB(glTexGeni) {
  WIN_BEGIN(cpu);
  shim_ready(cpu);
  glc_tex_geni(WA(cpu, 0), WA(cpu, 1), (int)WA(cpu, 2));
  WEND(cpu, 3);
}

GLSTUB(glTexGenfv) {
  WIN_BEGIN(cpu);
  float v[4];
  uint32_t p = WA(cpu, 2);
  shim_ready(cpu);
  if (!g_range(cpu, p, 16)) { WEND(cpu, 3); return; }
  memcpy(v, cpu->mem + p, 16);
  glc_tex_genfv(WA(cpu, 0), WA(cpu, 1), v);
  WEND(cpu, 3);
}

/* ---- raster / pixel transfer ---- */
GLSTUB(glPolygonMode) {
  WIN_BEGIN(cpu);
  shim_ready(cpu);
  glc_polygon_mode(WA(cpu, 0), WA(cpu, 1));
  WEND(cpu, 2);
}

GLSTUB(glHint) {
  WIN_BEGIN(cpu);
  shim_ready(cpu);
  glc_hint(WA(cpu, 0), WA(cpu, 1));
  WEND(cpu, 2);
}

GLSTUB(glRasterPos2i) {
  WIN_BEGIN(cpu);
  shim_ready(cpu);
  glc_raster_pos2i((int)WA(cpu, 0), (int)WA(cpu, 1));
  WEND(cpu, 2);
}

GLSTUB(glDrawPixels) {
  WIN_BEGIN(cpu);
  shim_ready(cpu);
  srec_gui_dp_calls++;
  if (srec_gui_probe) {
    int gpw = (int)WA(cpu, 0), gph = (int)WA(cpu, 1);
    uint32_t gpbytes = 0;
    if (gpw > 0 && gph > 0)
      gpbytes = glc_texture_source_bytes(WA(cpu, 2), WA(cpu, 3), gpw, gph);
    gui_probe_dump("dp", cpu, (uint32_t)g_ld32(cpu, win_sp_), gpw, gph, 0u,
                   WA(cpu, 2), WA(cpu, 3), WA(cpu, 4), gpbytes);
  }
  glc_draw_pixels((int)WA(cpu, 0), (int)WA(cpu, 1), WA(cpu, 2), WA(cpu, 3),
                  WA(cpu, 4));
  WEND(cpu, 5);
}

GLSTUB(glReadPixels) {
  WIN_BEGIN(cpu);
  shim_ready(cpu);
  glc_read_pixels((int)WA(cpu, 0), (int)WA(cpu, 1), (int)WA(cpu, 2),
                  (int)WA(cpu, 3), WA(cpu, 4), WA(cpu, 5), WA(cpu, 6));
  WEND(cpu, 7);
}

GLSTUB(glPixelStorei) {
  WIN_BEGIN(cpu);
  shim_ready(cpu);
  glc_pixel_storei(WA(cpu, 0), (int)WA(cpu, 1));
  WEND(cpu, 2);
}

GLSTUB(glScissor) {
  WIN_BEGIN(cpu);
  shim_ready(cpu);
  if (glvp_on() && glvp_scissor < 120u) {
    glvp_scissor++;
    win32_logf("glvp #%u glScissor(%d,%d,%d,%d) caller=%x", glvp_scissor,
               (int)WA(cpu, 0), (int)WA(cpu, 1), (int)WA(cpu, 2),
               (int)WA(cpu, 3), g_ld32(cpu, win_sp_));
  }
  glc_scissor((int)WA(cpu, 0), (int)WA(cpu, 1), (int)WA(cpu, 2), (int)WA(cpu, 3));
  WEND(cpu, 4);
}

GLSTUB(glDepthRange) {
  WIN_BEGIN(cpu);
  shim_ready(cpu);
  glc_depth_range((float)wa_d(cpu, 0), (float)wa_d(cpu, 1));
  WEND(cpu, 4);
}

GLSTUB(glFinish) {
  WIN_BEGIN(cpu);
  shim_ready(cpu);
  glc_finish();
  WEND(cpu, 0);
}

GLSTUB(glFlush) {
  WIN_BEGIN(cpu);
  shim_ready(cpu);
  glc_flush();
  WEND(cpu, 0);
}

GLSTUB(glIsEnabled) {
  WIN_BEGIN(cpu);
  shim_ready(cpu);
  WRET(cpu, 1, glc_is_enabled(WA(cpu, 0)) ? TRUE : FALSE);
}

/* ---- queries ---- */
GLSTUB(glGetString) {
  WIN_BEGIN(cpu);
  static const char *empty = "";
  char buf[256];
  uint32_t addr, dst;
  int n;
  shim_ready(cpu);
  if (WA(cpu, 0) == GL_EXTENSIONS) {
    /* port/extthunk: advertise exactly the families whose entry points the
     * thunk bridge serves (the layer's own list is the base set) */
    uint32_t ext = winext_gl_extension_string(cpu);
    if (ext) { WRET(cpu, 1, ext); return; }
  }
  addr = guest_scratch(cpu, 256);
  n = glc_get_string(WA(cpu, 0), buf, (int)sizeof buf);
  if (n < 0) {
    /* Unsupported name: return NULL, like a real driver does. */
    WRET(cpu, 1, 0);
  }
  dst = g_range(cpu, addr, (uint32_t)n + 1u) ? addr : 0;
  if (!dst) WRET(cpu, 1, 0);
  memcpy(cpu->mem + dst, buf, (size_t)n + 1u);
  (void)empty;
  WRET(cpu, 1, dst);
}

GLSTUB(glGetIntegerv) {
  WIN_BEGIN(cpu);
  int v[16];
  int n, i;
  uint32_t p = WA(cpu, 1);
  shim_ready(cpu);
  n = glc_get_integerv(WA(cpu, 0), v, 16);
  if (n > 0 && g_range(cpu, p, (uint32_t)n * 4u))
    for (i = 0; i < n; i++) g_st32(cpu, p + (uint32_t)i * 4u, (uint32_t)v[i]);
  WEND(cpu, 2);
}

GLSTUB(glGetFloatv) {
  WIN_BEGIN(cpu);
  float v[16];
  int n, i;
  uint32_t p = WA(cpu, 1);
  shim_ready(cpu);
  n = glc_get_floatv(WA(cpu, 0), v, 16);
  if (n > 0 && g_range(cpu, p, (uint32_t)n * 4u)) {
    for (i = 0; i < n; i++) {
      uint32_t bits;
      memcpy(&bits, &v[i], 4);
      g_st32(cpu, p + (uint32_t)i * 4u, bits);
    }
  }
  WEND(cpu, 2);
}

/* ====================================================================== */
/* glu32                                                                  */
/* ====================================================================== */
GLUSTUB(gluErrorString) {
  WIN_BEGIN(cpu);
  const char *msg;
  uint32_t addr;
  unsigned err = WA(cpu, 0);
  int n;
  shim_ready(cpu);
  switch (err) {
    case 0x0500: msg = "invalid enumerant"; break;
    case 0x0501: msg = "invalid value"; break;
    case 0x0502: msg = "invalid operation"; break;
    case 0x0503: msg = "stack overflow"; break;
    case 0x0504: msg = "stack underflow"; break;
    case 0x0505: msg = "out of memory"; break;
    default: msg = "unknown error"; break;
  }
  addr = guest_scratch(cpu, 64);
  n = (int)strlen(msg);
  if (!g_range(cpu, addr, (uint32_t)n + 1u)) { WRET(cpu, 1, 0); }
  memcpy(cpu->mem + addr, msg, (size_t)n + 1u);
  WRET(cpu, 1, addr);
}

GLUSTUB(gluOrtho2D) {
  WIN_BEGIN(cpu);
  double l, r, b, t;
  shim_ready(cpu);
  l = wa_d(cpu, 0); r = wa_d(cpu, 1); b = wa_d(cpu, 2); t = wa_d(cpu, 3);
  if (glvp_on() && glvp_ortho < 120u) {
    glvp_ortho++;
    win32_logf("glvp #%u gluOrtho2D l=%.2f r=%.2f b=%.2f t=%.2f caller=%x",
               glvp_ortho, l, r, b, t, g_ld32(cpu, win_sp_));
  }
  glc_ortho(l, r, b, t, -1.0, 1.0);
  WEND(cpu, 8);
}

/* Not imported by any shipped image, but cheap and useful for the port's own
 * debug overlays (and for any future binary that does link glu32). */
GLUSTUB(gluPerspective) {
  WIN_BEGIN(cpu);
  double fovy = wa_d(cpu, 0), aspect = wa_d(cpu, 1);
  double znear = wa_d(cpu, 2), zfar = wa_d(cpu, 3);
  double top, right;
  shim_ready(cpu);
  if (aspect == 0.0) { WEND(cpu, 8); return; }
  top = znear * (fovy * 3.14159265358979323846 / 360.0);
  /* tan() without libm: sin/cos series */
  {
    double x = fovy * 3.14159265358979323846 / 360.0;
    double x2 = x * x;
    double s = x * (1.0 - x2 / 6.0 * (1.0 - x2 / 20.0));
    double c = 1.0 - x2 / 2.0 * (1.0 - x2 / 12.0);
    top = znear * (s / c);
  }
  right = top * aspect;
  glc_frustum(-right, right, -top, top, znear, zfar);
  WEND(cpu, 8);
}

GLUSTUB(gluLookAt) {
  WIN_BEGIN(cpu);
  double ex = wa_d(cpu, 0), ey = wa_d(cpu, 1), ez = wa_d(cpu, 2);
  double cx = wa_d(cpu, 3), cy = wa_d(cpu, 4), cz = wa_d(cpu, 5);
  double ux = wa_d(cpu, 6), uy = wa_d(cpu, 7), uz = wa_d(cpu, 8);
  shim_ready(cpu);
  {
    float m[16];
    float fx = (float)(cx - ex), fy = (float)(cy - ey), fz = (float)(cz - ez);
    float len, s;
    /* normalise f with Newton iterations (no libm) */
    len = fx * fx + fy * fy + fz * fz;
    if (len <= 1e-20f) { WEND(cpu, 9); return; }
    s = len;
    for (int i = 0; i < 24; i++) s = 0.5f * (s + len / s);
    fx /= s; fy /= s; fz /= s;
    {
      float sx = fy * (float)uz - fz * (float)uy;
      float sy = fz * (float)ux - fx * (float)uz;
      float sz = fx * (float)uy - fy * (float)ux;
      float slen = sx * sx + sy * sy + sz * sz;
      float ss;
      if (slen <= 1e-20f) { WEND(cpu, 9); return; }
      ss = slen;
      for (int i = 0; i < 24; i++) ss = 0.5f * (ss + slen / ss);
      sx /= ss; sy /= ss; sz /= ss;
      {
        float tx = sy * fz - sz * fy;
        float ty = sz * fx - sx * fz;
        float tz = sx * fy - sy * fx;
        m[0] = sx; m[4] = sy; m[8] = sz; m[12] = 0.0f;
        m[1] = tx; m[5] = ty; m[9] = tz; m[13] = 0.0f;
        m[2] = -fx; m[6] = -fy; m[10] = -fz; m[14] = 0.0f;
        m[3] = 0.0f; m[7] = 0.0f; m[11] = 0.0f; m[15] = 1.0f;
        glc_mult_matrixf(m);
        glc_translatef((float)-ex, (float)-ey, (float)-ez);
      }
    }
  }
  WEND(cpu, 9);
}

/* ====================================================================== */
/* d3d8                                                                   */
/* ====================================================================== */
/* RndrGL.dll imports Direct3DCreate8 only to detect whether the D3D8 runtime
 * is present; the GL renderer never uses it.  Return NULL and say so once so a
 * failure to create the D3D device in the engine is explained by the log. */
void win_d3d8_Direct3DCreate8(struct cpu *cpu) {
  WIN_BEGIN(cpu);
  static int warned;
  if (!warned) {
    warned = 1;
    win32_logf("d3d8: Direct3DCreate8 -> NULL (this port renders through "
               "RndrGL + GLES3; run with VID_RENDER=OpenGL)");
  }
  WRET(cpu, 1, 0);
}
