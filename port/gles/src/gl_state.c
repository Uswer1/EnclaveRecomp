/* gl_state.c -- the GL state shadow, its translation to GLES 3.0 state, and
 * the query surface (glGet*).
 *
 * Design notes
 * ------------
 * GL 1.x state is a large global machine.  We keep the authoritative copy in
 * `glc_st` (declared in gl_compat.h) and translate it to GLES state in
 * glc_apply_state(), which glc_flush_batch() calls immediately before every
 * draw.  Two consequences:
 *
 *   - everything the game sets is recorded even with no context, so a headless
 *     run reaches the same decisions;
 *   - glPushAttrib/glPopAttrib need no GL support at all: the whole pushable
 *     attribute block is a plain struct we copy.
 *
 * Fixed-function features GLES has no state for (alpha test, fog, lighting,
 * texture env combine, flat shading) are translated by the emulation shader in
 * gl_shader_compat.c: the setters here only mark the uniform block dirty.
 */
#include "gl_compat.h"

glc_state glc_st;

/* ---- invert-agent (task-19): lighting trace --------------------------------
 * Host: SREC_WL_TRACE=1.  Android: temporary diagnostic build (bounded,
 * <= ~250 lines per run) - remove the __ANDROID__ branch after the fix is
 * validated on the device.  Prints the state changes that decide whether the
 * world is lit (GL_LIGHT0..7 enable flags, light/material parameters). */
#if defined(_WIN32) && !defined(__ANDROID__)
extern unsigned long __stdcall GetEnvironmentVariableA(const char *, char *,
                                                       unsigned long);
static int wl_trace_on(void) {
  static int s = -1;
  if (s < 0) {
    char b[8];
    s = (GetEnvironmentVariableA("SREC_WL_TRACE", b, sizeof b) && b[0] == '1')
            ? 1 : 0;
  }
  return s;
}
#elif defined(__ANDROID__)
#define wl_trace_on() 1
#else
#define wl_trace_on() 0
#endif

static unsigned wl_light_mask(void) {
  unsigned m = 0;
  int i;
  for (i = 0; i < GLC_MAX_LIGHTS; i++)
    if (glc_st.a.light[i].enabled) m |= 1u << i;
  return m;
}

/* Log each distinct (light mask, lighting, colour-material) tuple once. */
static void wl_state_log(void) {
  static unsigned seen[48];
  static unsigned nseen;
  unsigned m = wl_light_mask();
  unsigned key = m | ((glc_cap_on(GL_LIGHTING) ? 1u : 0u) << 8) |
                 ((glc_st.a.color_material ? 1u : 0u) << 9);
  unsigned i;
  for (i = 0; i < nseen; i++)
    if (seen[i] == key) return;
  if (nseen < 48u) {
    seen[nseen++] = key;
    glc_logf("wl-state mask=0x%X lighting=%u colmat=%u", m,
             glc_cap_on(GL_LIGHTING) ? 1u : 0u,
             glc_st.a.color_material ? 1u : 0u);
  }
}

/* True the first time a 4-float value tuple is seen for (a,b). */
static int wl_new4(unsigned a, unsigned b, const float *v,
                   float seen[][6], unsigned *key, unsigned *nseen,
                   unsigned maxseen) {
  unsigned i;
  for (i = 0; i < *nseen; i++) {
    if (key[i * 2] == a && key[i * 2 + 1] == b &&
        memcmp(&seen[i][0], v, 4 * sizeof(float)) == 0)
      return 0;
  }
  if (*nseen >= maxseen) return 0;
  key[*nseen * 2] = a;
  key[*nseen * 2 + 1] = b;
  memcpy(&seen[*nseen][0], v, 4 * sizeof(float));
  (*nseen)++;
  return 1;
}

/* Last values handed to GLES, so apply_state() can skip redundant calls. */
typedef struct applied_caps {
  uint32_t cap[GLC_MAX_CAPS];
  int8_t   on[GLC_MAX_CAPS];
  int      count;
} applied_caps;
static applied_caps g_applied;
static int g_warn_bad_enum;
static int g_warn_alpha_func;
static int g_warn_shade_flat;
/* Shader uniform dirty bits (gl_shader_compat.c). */
enum {
  GLC_DIRTY_MATRIX = 1u << 0,
  GLC_DIRTY_LIGHT = 1u << 1,
  GLC_DIRTY_MATERIAL = 1u << 2,
  GLC_DIRTY_FOG = 1u << 3,
  GLC_DIRTY_TEXENV = 1u << 4,
  GLC_DIRTY_ALPHA = 1u << 5,
  GLC_DIRTY_TEXGEN = 1u << 6,
  GLC_DIRTY_ALL = 0x7FFFFFFFu
};

/* Defined in gl_immediate.c, called before a state change lands so the batch
 * collected under the old state is drawn with it. */

/* Some detail: the local declarations below are redundant with gl_compat.h but
 * keep the intent obvious in this file. */
void glc_flush_batch(void);
void glc_state_forget_applied(void) { memset(&g_applied, 0, sizeof g_applied); }
void glc_shader_mark_dirty_all(void) { glc_shader_mark_dirty(0x7FFFFFFFu); }

/* ====================================================================== */
/* Capability table                                                       */
/* ====================================================================== */
int glc_cap_on(uint32_t cap) {
  int i;
  for (i = 0; i < GLC_MAX_CAPS; i++) {
    if (glc_st.a.caps[i].used && glc_st.a.caps[i].cap == cap)
      return glc_st.a.caps[i].on;
  }
  return 0;
}

static glc_cap_slot *cap_slot(uint32_t cap, int create) {
  int i, free_slot = -1;
  for (i = 0; i < GLC_MAX_CAPS; i++) {
    if (glc_st.a.caps[i].used) {
      if (glc_st.a.caps[i].cap == cap) return &glc_st.a.caps[i];
    } else if (free_slot < 0) {
      free_slot = i;
    }
  }
  if (!create || free_slot < 0) return NULL;
  glc_st.a.caps[free_slot].used = 1;
  glc_st.a.caps[free_slot].cap = cap;
  glc_st.a.caps[free_slot].on = 0;
  return &glc_st.a.caps[free_slot];
}

/* The caps that change what the rasteriser does; everything else (GL_DITHER,
 * GL_LINE_SMOOTH, ...) is accepted and ignored. */
static int cap_is_mapped(uint32_t cap) {
  switch (cap) {
    case GL_DEPTH_TEST:
    case GL_BLEND:
    case GL_CULL_FACE:
    case GL_SCISSOR_TEST:
    case GL_STENCIL_TEST:
      return 1;
    default:
      return 0;
  }
}

int glc_enable(uint32_t cap) {
  glc_cap_slot *s;
  if (glc_st.list_mode) {
    glc_list_record(GLL_ENABLE, (int)cap, 0, 0, NULL, 0);
    if (glc_st.list_mode == 1) return 1;
  }
  s = cap_slot(cap, 1);
  if (!s) {
    glc_warn_once(&g_warn_bad_enum, "glEnable(0x%X): capability table full", cap);
    return 0;
  }
  if (!s->on) {
    s->on = 1;
    glc_stat_state();
    glc_flush_batch();
    glc_shader_mark_dirty(GLC_DIRTY_ALL);
    /* invert-agent (task-19): GL_LIGHT0..7 / GL_COLOR_MATERIAL are not
     * special caps in GLES - mirror them into the shader state. */
    if (cap >= GL_LIGHT0 && cap < GL_LIGHT0 + GLC_MAX_LIGHTS) {
      glc_st.a.light[cap - GL_LIGHT0].enabled = 1;
      glc_shader_mark_dirty(GLC_DIRTY_ALL);
      if (wl_trace_on()) wl_state_log();
    } else if (cap == GL_COLOR_MATERIAL) {
      glc_st.a.color_material = 1;
      glc_shader_mark_dirty(GLC_DIRTY_MATERIAL);
      if (wl_trace_on()) wl_state_log();
    } else if (cap == GL_LIGHTING && wl_trace_on()) wl_state_log();
  }
  return 1;
}

int glc_disable(uint32_t cap) {
  glc_cap_slot *s;
  if (glc_st.list_mode) {
    glc_list_record(GLL_DISABLE, (int)cap, 0, 0, NULL, 0);
    if (glc_st.list_mode == 1) return 1;
  }
  s = cap_slot(cap, 1);
  if (!s) {
    glc_warn_once(&g_warn_bad_enum, "glDisable(0x%X): capability table full", cap);
    return 0;
  }
  if (s->on) {
    s->on = 0;
    glc_stat_state();
    glc_flush_batch();
    glc_shader_mark_dirty(GLC_DIRTY_ALL);
    if (cap >= GL_LIGHT0 && cap < GL_LIGHT0 + GLC_MAX_LIGHTS) {
      glc_st.a.light[cap - GL_LIGHT0].enabled = 0;
      glc_shader_mark_dirty(GLC_DIRTY_ALL);
      if (wl_trace_on()) wl_state_log();
    } else if (cap == GL_COLOR_MATERIAL) {
      glc_st.a.color_material = 0;
      glc_shader_mark_dirty(GLC_DIRTY_MATERIAL);
      if (wl_trace_on()) wl_state_log();
    } else if (cap == GL_LIGHTING && wl_trace_on()) wl_state_log();
  }
  return 1;
}

int glc_is_enabled(uint32_t cap) { return glc_cap_on(cap); }

/* ====================================================================== */
/* Defaults / reset                                                       */
/* ====================================================================== */
void glc_matrix_reset(void);

void glc_state_reset(void) {
  int i;
  memset(&glc_st, 0, sizeof glc_st);
  memset(&g_applied, 0, sizeof g_applied);

  glc_st.used = 1;
  glc_st.a.depth_func = GL_LESS;
  glc_st.a.depth_mask = 1;
  glc_st.a.depth_range[0] = 0.0f;
  glc_st.a.depth_range[1] = 1.0f;
  glc_st.a.blend_src = GL_ONE;
  glc_st.a.blend_dst = GL_ZERO;
  glc_st.a.blend_eq = GL_FUNC_ADD;
  glc_st.a.cull_mode = GL_BACK;
  glc_st.a.front_face = GL_CCW;
  glc_st.a.alpha_func = GL_ALWAYS;
  glc_st.a.alpha_ref = 0.0f;
  glc_st.a.stencil_func = GL_ALWAYS;
  glc_st.a.stencil_ref = 0;
  glc_st.a.stencil_value_mask = 0xFFFFFFFFu;
  glc_st.a.stencil_mask = 0xFFFFFFFFu;
  glc_st.a.stencil_fail = GL_KEEP;
  glc_st.a.stencil_zfail = GL_KEEP;
  glc_st.a.stencil_zpass = GL_KEEP;
  glc_st.a.clear_color[0] = 0.0f;
  glc_st.a.clear_color[1] = 0.0f;
  glc_st.a.clear_color[2] = 0.0f;
  glc_st.a.clear_color[3] = 0.0f;
  glc_st.a.clear_depth = 1.0f;
  glc_st.a.clear_stencil = 0;
  glc_st.a.fog_mode = GL_EXP;
  glc_st.a.fog_start = 0.0f;
  glc_st.a.fog_end = 1.0f;
  glc_st.a.fog_density = 1.0f;
  glc_st.a.fog_color[0] = 0.0f;
  glc_st.a.fog_color[1] = 0.0f;
  glc_st.a.fog_color[2] = 0.0f;
  glc_st.a.fog_color[3] = 0.0f;
  glc_st.a.shade_model = GL_SMOOTH;
  glc_st.a.light_model_ambient[0] = 0.2f;
  glc_st.a.light_model_ambient[1] = 0.2f;
  glc_st.a.light_model_ambient[2] = 0.2f;
  glc_st.a.light_model_ambient[3] = 1.0f;
  for (i = 0; i < GLC_MAX_LIGHTS; i++) {
    glc_light *l = &glc_st.a.light[i];
    l->enabled = 0;
    l->ambient[0] = 0.0f; l->ambient[1] = 0.0f;
    l->ambient[2] = 0.0f; l->ambient[3] = 1.0f;
    l->diffuse[0] = 1.0f; l->diffuse[1] = 1.0f;
    l->diffuse[2] = 1.0f; l->diffuse[3] = 1.0f;
    l->specular[0] = 1.0f; l->specular[1] = 1.0f;
    l->specular[2] = 1.0f; l->specular[3] = 1.0f;
    l->position[0] = 0.0f; l->position[1] = 0.0f;
    l->position[2] = 1.0f; l->position[3] = 0.0f;
    l->spot_direction[2] = -1.0f;
    l->spot_exponent = 0.0f;
    l->spot_cutoff = 180.0f;
    l->atten[0] = 1.0f; l->atten[1] = 0.0f; l->atten[2] = 0.0f;
  }
  glc_st.a.material.ambient[0] = 0.2f;
  glc_st.a.material.ambient[1] = 0.2f;
  glc_st.a.material.ambient[2] = 0.2f;
  glc_st.a.material.ambient[3] = 1.0f;
  glc_st.a.material.diffuse[0] = 0.8f;
  glc_st.a.material.diffuse[1] = 0.8f;
  glc_st.a.material.diffuse[2] = 0.8f;
  glc_st.a.material.diffuse[3] = 1.0f;
  glc_st.a.material.specular[3] = 1.0f;
  glc_st.a.material.emission[3] = 1.0f;
  glc_st.a.material.shininess = 0.0f;
  glc_st.a.color_material_face = GL_FRONT_AND_BACK;
  glc_st.a.color_material_mode = GL_AMBIENT_AND_DIFFUSE;
  for (i = 0; i < GLC_MAX_TEXTURE_UNITS; i++) {
    glc_st.a.texenv[i].mode = GL_MODULATE;
    glc_st.a.texenv[i].color[3] = 1.0f;
    glc_st.a.texenv[i].scale_rgb = 1;
    glc_st.a.texenv[i].scale_alpha = 1;
    glc_st.a.texgen[i].mode_s = GL_OBJECT_LINEAR;
    glc_st.a.texgen[i].mode_t = GL_OBJECT_LINEAR;
    glc_st.a.texgen[i].plane_s[0] = 1.0f;
    glc_st.a.texgen[i].plane_t[1] = 1.0f;
  }
  glc_st.a.poly_front_mode = GL_FILL;
  glc_st.a.poly_back_mode = GL_FILL;
  glc_st.a.line_width = 1.0f;
  glc_st.a.point_size = 1.0f;
  glc_st.a.color_mask[0] = 1;
  glc_st.a.color_mask[1] = 1;
  glc_st.a.color_mask[2] = 1;
  glc_st.a.color_mask[3] = 1;
  glc_st.matrix_mode = GL_MODELVIEW;
  glc_st.a.matrix_mode = GL_MODELVIEW;
  glc_st.unpack_alignment = 4;
  glc_st.pack_alignment = 4;
  glc_st.active_unit = 0;
  glc_st.cur_color[0] = 1.0f;
  glc_st.cur_color[1] = 1.0f;
  glc_st.cur_color[2] = 1.0f;
  glc_st.cur_color[3] = 1.0f;
  glc_st.cur_normal[2] = 1.0f;
  glc_st.cur_fog = 0.0f;

  /* GL 1.1 default enabled capabilities we care about */
  cap_slot(GL_DITHER, 1)->on = 1;

  glc_matrix_reset();
  glc_shader_mark_dirty(GLC_DIRTY_ALL);
}

/* ====================================================================== */
/* Push/pop attributes                                                    */
/* ====================================================================== */
static glc_attrib *g_attr_stack;
static int g_attr_top;
static int g_warn_attr_overflow;

void glc_push_attrib(uint32_t mask) {
  GLC_LIST_ONLY(GLL_PUSHATTRIB, (int)mask, 0, 0, NULL, 0);   /* we push the whole block; restoring a superset is harmless */
  if (!g_attr_stack) {
    g_attr_stack = (glc_attrib *)glc_alloc(sizeof(glc_attrib) * GLC_ATTR_STACK_DEPTH);
    if (!g_attr_stack) {
      glc_warn_once(&g_warn_attr_overflow, "glPushAttrib: out of memory");
      return;
    }
    g_attr_top = 0;
  }
  if (g_attr_top >= GLC_ATTR_STACK_DEPTH) {
    glc_warn_once(&g_warn_attr_overflow,
                  "glPushAttrib: stack depth %d exceeded, ignored",
                  GLC_ATTR_STACK_DEPTH);
    return;
  }
  glc_flush_batch();
  g_attr_stack[g_attr_top++] = glc_st.a;
}

void glc_pop_attrib(void) {
  GLC_LIST_ONLY(GLL_POPATTRIB, 0, 0, 0, NULL, 0);
  if (!g_attr_stack || g_attr_top <= 0) {
    glc_warn_once(&g_warn_attr_overflow, "glPopAttrib: attribute stack empty");
    return;
  }
  glc_flush_batch();
  glc_st.a = g_attr_stack[--g_attr_top];
  glc_st.matrix_mode = glc_st.a.matrix_mode;
  glc_shader_mark_dirty(GLC_DIRTY_ALL);
}

/* ====================================================================== */
/* Setters                                                                */
/* ====================================================================== */
static void changed(uint32_t dirty) {
  glc_stat_state();
  glc_flush_batch();
  glc_shader_mark_dirty(dirty);
}

void glc_blend_func(uint32_t src, uint32_t dst) {
  static int warn;
  GLC_LIST_ONLY(GLL_BLENDFUNC, (int)src, (int)dst, 0, NULL, 0);
  switch (src) {
    case GL_ZERO: case GL_ONE: case GL_SRC_COLOR: case GL_ONE_MINUS_SRC_COLOR:
    case GL_DST_COLOR: case GL_ONE_MINUS_DST_COLOR: case GL_SRC_ALPHA:
    case GL_ONE_MINUS_SRC_ALPHA: case GL_DST_ALPHA: case GL_ONE_MINUS_DST_ALPHA:
    case GL_SRC_ALPHA_SATURATE:
      break;
    default:
      glc_warn_once(&warn, "glBlendFunc(0x%X,0x%X): factor approximated", src, dst);
      break;
  }
  glc_st.a.blend_src = (int)src;
  glc_st.a.blend_dst = (int)dst;
  changed(GLC_DIRTY_ALL);
}

void glc_blend_equation(uint32_t eq) {
  static int warn;
  switch (eq) {
    case GL_FUNC_ADD: case GL_FUNC_SUBTRACT: case GL_FUNC_REVERSE_SUBTRACT:
    case GL_MIN: case GL_MAX:
      glc_st.a.blend_eq = (int)eq;
      changed(GLC_DIRTY_ALL);
      break;
    default:
      glc_warn_once(&warn, "glBlendEquation(0x%X) ignored", eq);
      break;
  }
}

void glc_depth_func(uint32_t func) {
  GLC_LIST_ONLY(GLL_DEPTHFUNC, (int)func, 0, 0, NULL, 0);
  glc_st.a.depth_func = (int)func;
  changed(GLC_DIRTY_ALL);
}

void glc_depth_mask(int flag) {
  GLC_LIST_ONLY(GLL_DEPTHMASK, flag, 0, 0, NULL, 0);
  glc_st.a.depth_mask = flag ? 1 : 0;
  changed(GLC_DIRTY_ALL);
}

void glc_depth_range(float near_, float far_) {
  glc_st.a.depth_range[0] = near_;
  glc_st.a.depth_range[1] = far_;
  changed(GLC_DIRTY_ALL);
}

void glc_cull_face(uint32_t mode) {
  GLC_LIST_ONLY(GLL_CULLFACE, (int)mode, 0, 0, NULL, 0);
  glc_st.a.cull_mode = (int)mode;
  changed(GLC_DIRTY_ALL);
}

void glc_front_face(uint32_t mode) {
  GLC_LIST_ONLY(GLL_FRONTFACE, (int)mode, 0, 0, NULL, 0);
  glc_st.a.front_face = (int)mode;
  changed(GLC_DIRTY_ALL);
}

void glc_alpha_func(uint32_t func, float ref) {
  float rec[1];
  rec[0] = ref;
  GLC_LIST_ONLY(GLL_ALPHAFUNC, (int)func, 0, 0, rec, 1);
  switch (func) {
    case GL_NEVER: case GL_LESS: case GL_EQUAL: case GL_LEQUAL:
    case GL_GREATER: case GL_NOTEQUAL: case GL_GEQUAL: case GL_ALWAYS:
      glc_st.a.alpha_func = (int)func;
      break;
    default:
      glc_warn_once(&g_warn_alpha_func, "glAlphaFunc(0x%X) ignored", func);
      glc_st.a.alpha_func = GL_ALWAYS;
      break;
  }
  glc_st.a.alpha_ref = ref;
  changed(GLC_DIRTY_ALPHA);
}

void glc_shade_model(uint32_t mode) {
  GLC_LIST_ONLY(GLL_SHADEMODEL, (int)mode, 0, 0, NULL, 0);
  if (mode != GL_FLAT && mode != GL_SMOOTH) {
    glc_warn_once(&g_warn_bad_enum, "glShadeModel(0x%X) ignored", mode);
    return;
  }
  if (mode == GL_FLAT)
    glc_warn_once(&g_warn_shade_flat,
                  "glShadeModel(GL_FLAT): interpolated (approximation)");
  glc_st.a.shade_model = (int)mode;
  changed(GLC_DIRTY_ALL);
}

void glc_color_mask(int r, int g, int b, int a) {
  float rec[1];
  rec[0] = (float)a;
  GLC_LIST_ONLY(GLL_COLORMASK, r, g, b, rec, 1);
  glc_st.a.color_mask[0] = r ? 1 : 0;
  glc_st.a.color_mask[1] = g ? 1 : 0;
  glc_st.a.color_mask[2] = b ? 1 : 0;
  glc_st.a.color_mask[3] = a ? 1 : 0;
  changed(GLC_DIRTY_ALL);
}

void glc_scissor(int x, int y, int w, int h) {
  float rec[1];
  rec[0] = (float)h;
  GLC_LIST_ONLY(GLL_SCISSOR, x, y, w, rec, 1);
  glc_st.a.scissor_box[0] = x;
  glc_st.a.scissor_box[1] = y;
  glc_st.a.scissor_box[2] = w < 0 ? 0 : w;
  glc_st.a.scissor_box[3] = h < 0 ? 0 : h;
  changed(GLC_DIRTY_ALL);
}

void glc_viewport(int x, int y, int w, int h) {
  float rec[1];
  rec[0] = (float)h;
  GLC_LIST_ONLY(GLL_VIEWPORT, x, y, w, rec, 1);
  glc_st.a.viewport[0] = x;
  glc_st.a.viewport[1] = y;
  glc_st.a.viewport[2] = w < 0 ? 0 : w;
  glc_st.a.viewport[3] = h < 0 ? 0 : h;
  changed(GLC_DIRTY_ALL);
}

void glc_clear_color(float r, float g, float b, float a) {
  glc_st.a.clear_color[0] = r;
  glc_st.a.clear_color[1] = g;
  glc_st.a.clear_color[2] = b;
  glc_st.a.clear_color[3] = a;
}

void glc_clear_depth(float d) { glc_st.a.clear_depth = d; }
void glc_clear_stencil(int s) { glc_st.a.clear_stencil = s; }

void glc_clear(uint32_t mask) {
  const glc_backend *d;
  glc_flush_batch();
  d = glc_dev();
  if (!d) return;
  glc_apply_state();
  if (d->clear) d->clear(mask);
}

void glc_polygon_mode(uint32_t face, uint32_t mode) {
  static int warn;
  GLC_LIST_ONLY(GLL_POLYGONMODE, (int)face, (int)mode, 0, NULL, 0);
  if (mode != GL_FILL && mode != GL_LINE && mode != GL_POINT) {
    glc_warn_once(&warn, "glPolygonMode(0x%X,0x%X) ignored", face, mode);
    return;
  }
  /* Point rasterisation is not worth the extra draw path; lines are, the game
   * uses GL_LINE for debug wireframe and some UI. */
  if (mode == GL_POINT && face != GL_FRONT)
    glc_warn_once(&warn, "glPolygonMode(GL_POINT): drawn as lines");
  switch (face) {
    case GL_FRONT:
      glc_st.a.poly_front_mode = (int)(mode == GL_POINT ? GL_LINE : mode);
      break;
    case GL_BACK:
      glc_st.a.poly_back_mode = (int)(mode == GL_POINT ? GL_LINE : mode);
      break;
    case GL_FRONT_AND_BACK:
    default:
      glc_st.a.poly_front_mode = (int)(mode == GL_POINT ? GL_LINE : mode);
      glc_st.a.poly_back_mode = glc_st.a.poly_front_mode;
      break;
  }
  changed(GLC_DIRTY_ALL);
}

void glc_line_width(float w) {
  glc_st.a.line_width = w;
  changed(GLC_DIRTY_ALL);
}

void glc_point_size(float s) { glc_st.a.point_size = s; }

void glc_hint(uint32_t target, uint32_t mode) {
  static int warn;
  (void)target;
  (void)mode;
  /* GLES has only GL_GENERATE_MIPMAP_HINT; everything else is a no-op there. */
  glc_warn_once(&warn, "glHint: hints accepted and ignored (GLES has none)");
}

void glc_pixel_storei(uint32_t pname, int value) {
  const glc_backend *d = glc_dev();
  switch (pname) {
    case GL_UNPACK_ALIGNMENT:
      if (value != 1 && value != 2 && value != 4 && value != 8) {
        glc_warn_once(&g_warn_bad_enum, "glPixelStorei(alignment=%d) ignored",
                      value);
        return;
      }
      glc_st.unpack_alignment = value;
      break;
    case GL_PACK_ALIGNMENT:
      glc_st.pack_alignment = value;
      break;
    case GL_UNPACK_ROW_LENGTH:
    case GL_UNPACK_SKIP_ROWS:
    case GL_UNPACK_SKIP_PIXELS:
    case GL_PACK_ROW_LENGTH:
    case GL_PACK_SKIP_ROWS:
    case GL_PACK_SKIP_PIXELS:
    case GL_UNPACK_SWAP_BYTES:
    case GL_PACK_SWAP_BYTES:
      break;
    default:
      glc_warn_once(&g_warn_bad_enum, "glPixelStorei(0x%X) ignored", pname);
      return;
  }
  if (d && d->pixel_storei) {
    switch (pname) {
      case GL_UNPACK_ALIGNMENT:
      case GL_PACK_ALIGNMENT:
      case GL_UNPACK_ROW_LENGTH:
      case GL_UNPACK_SKIP_ROWS:
      case GL_UNPACK_SKIP_PIXELS:
      case GL_PACK_ROW_LENGTH:
      case GL_PACK_SKIP_ROWS:
      case GL_PACK_SKIP_PIXELS:
        d->pixel_storei(pname, value);
        break;
      default:
        break;
    }
  }
}

void glc_stencil_mask(uint32_t mask) {
  glc_st.a.stencil_mask = (int)mask;
  changed(GLC_DIRTY_ALL);
}

void glc_stencil_func(uint32_t func, int ref, uint32_t mask) {
  glc_st.a.stencil_func = (int)func;
  glc_st.a.stencil_ref = ref;
  glc_st.a.stencil_value_mask = (int)mask;
  changed(GLC_DIRTY_ALL);
}

void glc_stencil_op(uint32_t fail, uint32_t zfail, uint32_t zpass) {
  glc_st.a.stencil_fail = (int)fail;
  glc_st.a.stencil_zfail = (int)zfail;
  glc_st.a.stencil_zpass = (int)zpass;
  changed(GLC_DIRTY_ALL);
}

/* ---- fog ---- */
void glc_fogf(uint32_t pname, float value) {
  float rec[1];
  rec[0] = value;
  GLC_LIST_ONLY(GLL_FOGF, (int)pname, 0, 0, rec, 1);
  switch (pname) {
    case GL_FOG_START: glc_st.a.fog_start = value; break;
    case GL_FOG_END: glc_st.a.fog_end = value; break;
    case GL_FOG_DENSITY: glc_st.a.fog_density = value; break;
    case GL_FOG_INDEX: glc_st.a.fog_index = value; break;
    case GL_FOG_MODE: glc_st.a.fog_mode = (int)value; break;
    case GL_FOG_COLOR:
      glc_st.a.fog_color[0] = value;
      glc_st.a.fog_color[1] = value;
      glc_st.a.fog_color[2] = value;
      glc_st.a.fog_color[3] = 1.0f;
      break;
    default:
      glc_warn_once(&g_warn_bad_enum, "glFogf(0x%X) ignored", pname);
      return;
  }
  changed(GLC_DIRTY_FOG);
}

void glc_fogi(uint32_t pname, int value) {
  GLC_LIST_ONLY(GLL_FOGI, (int)pname, value, 0, NULL, 0);
  switch (pname) {
    case GL_FOG_MODE:
      if (value != GL_LINEAR && value != GL_EXP && value != GL_EXP2) {
        glc_warn_once(&g_warn_bad_enum, "glFogi(GL_FOG_MODE, 0x%X) ignored",
                      value);
        return;
      }
      glc_st.a.fog_mode = value;
      changed(GLC_DIRTY_FOG);
      return;
    default:
      glc_fogf(pname, (float)value);
      return;
  }
}

void glc_fogfv(uint32_t pname, const float *v) {
  if (!v) return;
  GLC_LIST_ONLY(GLL_FOGFV, (int)pname, 0, 0, v, 4);
  if (pname == GL_FOG_COLOR) {
    glc_st.a.fog_color[0] = v[0];
    glc_st.a.fog_color[1] = v[1];
    glc_st.a.fog_color[2] = v[2];
    glc_st.a.fog_color[3] = v[3];
    changed(GLC_DIRTY_FOG);
    return;
  }
  glc_fogf(pname, v[0]);
}

void glc_fogiv(uint32_t pname, const int *v) {
  if (!v) return;
  GLC_LIST_ONLY(GLL_FOGIV, (int)pname, 0, 0, NULL, 0);
  if (pname == GL_FOG_COLOR) {
    float f[4];
    f[0] = (float)v[0];
    f[1] = (float)v[1];
    f[2] = (float)v[2];
    f[3] = (float)v[3];
    glc_fogfv(pname, f);
    return;
  }
  glc_fogi(pname, v[0]);
}

/* ---- lighting ---- */
static glc_light *light_of(uint32_t light, int create) {
  (void)create;
  if (light >= GL_LIGHT0 && light < GL_LIGHT0 + 8) {
    uint32_t idx = light - GL_LIGHT0;
    if (idx >= GLC_MAX_LIGHTS) {
      static int warn;
      glc_warn_once(&warn, "light %u beyond the %d the shader emulates (ignored)",
                    idx, GLC_MAX_LIGHTS);
      return NULL;
    }
    return &glc_st.a.light[idx];
  }
  return NULL;
}

void glc_lightf(uint32_t light, uint32_t pname, float value) {
  glc_light *l;
  float rec[1];
  rec[0] = value;
  GLC_LIST_ONLY(GLL_LIGHTF, (int)light, (int)pname, 0, rec, 1);
  if (wl_trace_on()) {
    static float seen[64][6];
    static unsigned key[128], nseen;
    float t[4] = {value, 0.0f, 0.0f, 0.0f};
    if (wl_new4(light, pname, t, seen, key, &nseen, 64u))
      glc_logf("wl-lightf light=0x%X idx=%d pname=0x%X v=%3f",
               (unsigned)light, (int)light - (int)GL_LIGHT0, (unsigned)pname,
               value);
  }
  l = light_of(light, 0);
  if (!l) {
    glc_warn_once(&g_warn_bad_enum, "glLightf(0x%X) ignored", light);
    return;
  }
  switch (pname) {
    case GL_SPOT_EXPONENT: l->spot_exponent = value; break;
    case GL_SPOT_CUTOFF: l->spot_cutoff = value; break;
    case GL_CONSTANT_ATTENUATION: l->atten[0] = value; break;
    case GL_LINEAR_ATTENUATION: l->atten[1] = value; break;
    case GL_QUADRATIC_ATTENUATION: l->atten[2] = value; break;
    default:
      glc_warn_once(&g_warn_bad_enum, "glLightf(0x%X) ignored", pname);
      return;
  }
  changed(GLC_DIRTY_LIGHT);
}

void glc_lightfv(uint32_t light, uint32_t pname, const float *v) {
  glc_light *l;
  GLC_LIST_ONLY(GLL_LIGHTFV, (int)light, (int)pname, 0, v, 4);
  if (wl_trace_on()) {
    static float seen[96][6];
    static unsigned key[192], nseen;
    float t[4] = {v ? v[0] : 0.0f, v ? v[1] : 0.0f, v ? v[2] : 0.0f,
                  v ? v[3] : 0.0f};
    if (wl_new4(light, pname, t, seen, key, &nseen, 96u))
      glc_logf("wl-lightfv light=0x%X idx=%d pname=0x%X v=%3f,%3f,%3f,%3f",
               (unsigned)light, (int)light - (int)GL_LIGHT0, (unsigned)pname,
               t[0], t[1], t[2], t[3]);
  }
  l = light_of(light, 0);
  if (!l || !v) {
    glc_warn_once(&g_warn_bad_enum, "glLightfv(0x%X) ignored", light);
    return;
  }
  switch (pname) {
    case GL_AMBIENT: memcpy(l->ambient, v, 4 * sizeof(float)); break;
    case GL_DIFFUSE: memcpy(l->diffuse, v, 4 * sizeof(float)); break;
    case GL_SPECULAR: memcpy(l->specular, v, 4 * sizeof(float)); break;
    case GL_POSITION: {
      /* GL transforms the position by the current modelview matrix at the
       * time of the call and stores it in eye space. */
      float in[4], out[4];
      memcpy(in, v, 4 * sizeof(float));
      glc_mat4_transform_point(glc_st.mv, in, out);
      memcpy(l->position, out, 4 * sizeof(float));
      break;
    }
    case GL_SPOT_DIRECTION: {
      float in[4] = {v[0], v[1], v[2], 0.0f}, out[4];
      glc_mat4_transform_point(glc_st.mv, in, out);
      l->spot_direction[0] = out[0];
      l->spot_direction[1] = out[1];
      l->spot_direction[2] = out[2];
      break;
    }
    case GL_SPOT_EXPONENT: l->spot_exponent = v[0]; break;
    case GL_SPOT_CUTOFF: l->spot_cutoff = v[0]; break;
    case GL_CONSTANT_ATTENUATION: l->atten[0] = v[0]; break;
    case GL_LINEAR_ATTENUATION: l->atten[1] = v[0]; break;
    case GL_QUADRATIC_ATTENUATION: l->atten[2] = v[0]; break;
    default:
      glc_warn_once(&g_warn_bad_enum, "glLightfv(0x%X) ignored", pname);
      return;
  }
  changed(GLC_DIRTY_LIGHT);
}

void glc_light_modelfv(uint32_t pname, const float *v) {
  if (!v) return;
  GLC_LIST_ONLY(GLL_LIGHTMODELFV, (int)pname, 0, 0, v, 4);
  if (wl_trace_on()) {
    static float seen[16][6];
    static unsigned key[32], nseen;
    if (wl_new4(pname, 0u, v, seen, key, &nseen, 16u))
      glc_logf("wl-lightmodel pname=0x%X v=%3f,%3f,%3f,%3f",
               (unsigned)pname, v[0], v[1], v[2], v[3]);
  }
  switch (pname) {
    case GL_LIGHT_MODEL_AMBIENT:
      memcpy(glc_st.a.light_model_ambient, v, 4 * sizeof(float));
      break;
    case GL_LIGHT_MODEL_LOCAL_VIEWER:
      glc_st.a.light_model_local_viewer = v[0] != 0.0f;
      break;
    case GL_LIGHT_MODEL_TWO_SIDE:
      glc_st.a.light_model_two_side = v[0] != 0.0f;
      break;
    default:
      glc_warn_once(&g_warn_bad_enum, "glLightModelfv(0x%X) ignored", pname);
      return;
  }
  changed(GLC_DIRTY_LIGHT);
}

void glc_materialfv(uint32_t face, uint32_t pname, const float *v) {
  static int warn;
  GLC_LIST_ONLY(GLL_MATERIALFV, (int)face, (int)pname, 0, v, 4);
  if (!v) return;
  if (wl_trace_on()) {
    static float seen[64][6];
    static unsigned key[128], nseen;
    if (wl_new4(face, pname, v, seen, key, &nseen, 64u))
      glc_logf("wl-material face=0x%X pname=0x%X v=%3f,%3f,%3f,%3f",
               (unsigned)face, (unsigned)pname, v[0], v[1], v[2], v[3]);
  }
  if (face != GL_FRONT && face != GL_BACK && face != GL_FRONT_AND_BACK) {
    glc_warn_once(&g_warn_bad_enum, "glMaterialfv(face=0x%X) ignored", face);
    return;
  }
  if (face == GL_BACK)
    glc_warn_once(&warn, "glMaterialfv(GL_BACK): single-sided material used");
  switch (pname) {
    case GL_AMBIENT: memcpy(glc_st.a.material.ambient, v, 4 * sizeof(float)); break;
    case GL_DIFFUSE: memcpy(glc_st.a.material.diffuse, v, 4 * sizeof(float)); break;
    case GL_SPECULAR: memcpy(glc_st.a.material.specular, v, 4 * sizeof(float)); break;
    case GL_EMISSION: memcpy(glc_st.a.material.emission, v, 4 * sizeof(float)); break;
    case GL_AMBIENT_AND_DIFFUSE:
      memcpy(glc_st.a.material.ambient, v, 4 * sizeof(float));
      memcpy(glc_st.a.material.diffuse, v, 4 * sizeof(float));
      break;
    case GL_SHININESS:
      glc_st.a.material.shininess = v[0] > 128.0f ? 128.0f : v[0];
      break;
    default:
      glc_warn_once(&g_warn_bad_enum, "glMaterialfv(0x%X) ignored", pname);
      return;
  }
  changed(GLC_DIRTY_MATERIAL);
}

void glc_color_material(uint32_t face, uint32_t mode) {
  glc_st.a.color_material_face = (int)face;
  glc_st.a.color_material_mode = (int)mode;
  changed(GLC_DIRTY_MATERIAL);
}

/* ---- texture environment ---- */
static int unit_of(uint32_t target, int *out_unit) {
  if (target == GL_TEXTURE_ENV || target == GL_TEXTURE_2D ||
      target == GL_TEXTURE_1D || target == GL_TEXTURE_3D ||
      target == GL_TEXTURE_CUBE_MAP) {
    *out_unit = glc_st.active_unit;
    return 1;
  }
  if (target >= GL_TEXTURE0 && target < GL_TEXTURE0 + 32) {
    *out_unit = (int)(target - GL_TEXTURE0);
    if (*out_unit >= GLC_MAX_TEXTURE_UNITS) *out_unit = GLC_MAX_TEXTURE_UNITS - 1;
    return 1;
  }
  return 0;
}

void glc_tex_envi(uint32_t target, uint32_t pname, int value) {
  int u = 0;
  GLC_LIST_ONLY(GLL_TEXENVI, (int)target, (int)pname, value, NULL, 0);
  glc_texenv *e;
  if (!unit_of(target, &u)) {
    glc_warn_once(&g_warn_bad_enum, "glTexEnvi(target=0x%X) ignored", target);
    return;
  }
  e = &glc_st.a.texenv[u];
  switch (pname) {
    case GL_TEXTURE_ENV_MODE:
      switch ((uint32_t)value) {
        case GL_MODULATE: case GL_DECAL: case GL_REPLACE: case GL_BLEND:
        case GL_ADD:
          e->mode = value;
          break;
        case GL_COMBINE:
          e->mode = value;
          glc_warn_once(&g_warn_bad_enum,
                        "glTexEnvi(GL_COMBINE): approximated as MODULATE");
          break;
        default:
          glc_warn_once(&g_warn_bad_enum,
                        "glTexEnvi(GL_TEXTURE_ENV_MODE, 0x%X) ignored", value);
          return;
      }
      break;
    case GL_COMBINE_RGB: e->combine_rgb = value; break;
    case GL_COMBINE_ALPHA: e->combine_alpha = value; break;
    case GL_SOURCE0_RGB: e->src_rgb[0] = value; break;
    case GL_SOURCE1_RGB: e->src_rgb[1] = value; break;
    case GL_SOURCE2_RGB: e->src_rgb[2] = value; break;
    case GL_RGB_SCALE: e->scale_rgb = value; break;
    default:
      glc_warn_once(&g_warn_bad_enum, "glTexEnvi(0x%X) ignored", pname);
      return;
  }
  changed(GLC_DIRTY_TEXENV);
}

void glc_tex_envf(uint32_t target, uint32_t pname, float value) {
  glc_tex_envi(target, pname, (int)value);
}

void glc_tex_envfv(uint32_t target, uint32_t pname, const float *v) {
  int u = 0;
  GLC_LIST_ONLY(GLL_TEXENVFV, (int)target, (int)pname, 0, v, 4);
  if (!v) return;
  if (!unit_of(target, &u)) {
    glc_warn_once(&g_warn_bad_enum, "glTexEnvfv(target=0x%X) ignored", target);
    return;
  }
  if (pname == GL_TEXTURE_ENV_COLOR) {
    memcpy(glc_st.a.texenv[u].color, v, 4 * sizeof(float));
    changed(GLC_DIRTY_TEXENV);
    return;
  }
  glc_tex_envi(target, pname, (int)v[0]);
}

int glc_get_tex_enviv(uint32_t target, uint32_t pname, int *out) {
  int u = 0;
  if (!out || !unit_of(target, &u)) return -1;
  switch (pname) {
    case GL_TEXTURE_ENV_MODE: *out = glc_st.a.texenv[u].mode; return 1;
    case GL_COMBINE_RGB: *out = glc_st.a.texenv[u].combine_rgb; return 1;
    case GL_COMBINE_ALPHA: *out = glc_st.a.texenv[u].combine_alpha; return 1;
    case GL_SOURCE0_RGB: *out = glc_st.a.texenv[u].src_rgb[0]; return 1;
    case GL_SOURCE1_RGB: *out = glc_st.a.texenv[u].src_rgb[1]; return 1;
    case GL_SOURCE2_RGB: *out = glc_st.a.texenv[u].src_rgb[2]; return 1;
    case GL_RGB_SCALE: *out = glc_st.a.texenv[u].scale_rgb; return 1;
    default: return -1;
  }
}

/* ---- texture coordinate generation ---- */
void glc_tex_geni(uint32_t coord, uint32_t pname, int value) {
  int u = glc_st.active_unit;
  glc_texgen *g;
  if (u >= GLC_MAX_TEXTURE_UNITS) u = GLC_MAX_TEXTURE_UNITS - 1;
  g = &glc_st.a.texgen[u];
  switch (pname) {
    case GL_TEXTURE_GEN_S: g->enabled = value ? 1 : 0; break;
    case GL_TEXTURE_GEN_T: break;
    case GL_TEXTURE_GEN_R: break;
    case GL_TEXTURE_GEN_Q: break;
    case GL_OBJECT_LINEAR:
    case GL_EYE_LINEAR:
    case GL_SPHERE_MAP:
    case GL_NORMAL_MAP:
    case GL_REFLECTION_MAP:
      if (coord == GL_TEXTURE_GEN_S) g->mode_s = value;
      else if (coord == GL_TEXTURE_GEN_T) g->mode_t = value;
      else break;
      break;
    default:
      glc_warn_once(&g_warn_bad_enum, "glTexGeni(0x%X) ignored", pname);
      return;
  }
  changed(GLC_DIRTY_TEXGEN);
}

void glc_tex_genfv(uint32_t coord, uint32_t pname, const float *v) {
  int u = glc_st.active_unit;
  glc_texgen *g;
  if (!v) return;
  if (u >= GLC_MAX_TEXTURE_UNITS) u = GLC_MAX_TEXTURE_UNITS - 1;
  g = &glc_st.a.texgen[u];
  if (pname == GL_OBJECT_PLANE || pname == GL_EYE_PLANE) {
    if (coord == GL_TEXTURE_GEN_S) memcpy(g->plane_s, v, 4 * sizeof(float));
    else if (coord == GL_TEXTURE_GEN_T) memcpy(g->plane_t, v, 4 * sizeof(float));
    else {
      glc_warn_once(&g_warn_bad_enum, "glTexGenfv(coord=0x%X) ignored", coord);
      return;
    }
    changed(GLC_DIRTY_TEXGEN);
    return;
  }
  glc_tex_geni(coord, pname, (int)v[0]);
}

/* ---- synchronisation ---- */
void glc_finish(void) {
  const glc_backend *d;
  glc_flush_batch();
  d = glc_dev();
  if (d && d->finish) d->finish();
}

void glc_flush(void) {
  const glc_backend *d;
  glc_flush_batch();
  d = glc_dev();
  if (d && d->flush) d->flush();
}

/* ====================================================================== */
/* glReadPixels                                                           */
/* ====================================================================== */
void glc_read_pixels(int x, int y, int w, int h, uint32_t format, uint32_t type,
                     uint32_t guest_addr) {
  static int warn_big, warn_fmt;
  const glc_backend *d;
  uint8_t *dst;
  uint32_t need, pixel_bytes;
  glc_flush_batch();

  if (w <= 0 || h <= 0) return;
  if ((int64_t)w * (int64_t)h > 16 * 1024 * 1024) {
    glc_warn_once(&warn_big, "glReadPixels(%dx%d): too large, skipped", w, h);
    return;
  }
  if (format != GL_RGBA && format != GL_RGB && format != GL_BGRA &&
      format != GL_LUMINANCE && format != GL_ALPHA) {
    glc_warn_once(&warn_fmt, "glReadPixels(format=0x%X): unsupported", format);
    format = GL_RGBA;
  }
  if (type != GL_UNSIGNED_BYTE) {
    glc_warn_once(&warn_fmt, "glReadPixels(type=0x%X): unsupported", type);
    type = GL_UNSIGNED_BYTE;
  }
  pixel_bytes = (format == GL_RGBA || format == GL_BGRA) ? 4 : 3;
  if (format == GL_LUMINANCE || format == GL_ALPHA) pixel_bytes = 1;
  /* row stride honours GL_PACK_ALIGNMENT */
  {
    uint32_t row = (uint32_t)w * pixel_bytes;
    uint32_t align = (uint32_t)(glc_st.pack_alignment ? glc_st.pack_alignment : 4);
    need = ((row + align - 1) / align) * align * (uint32_t)h;
  }
  if (!need) return;
  dst = (uint8_t *)glc_guest_ptr(guest_addr, need);
  if (!dst) {
    glc_warn_once(&warn_fmt, "glReadPixels: guest buffer 0x%X+%u out of range",
                  guest_addr, need);
    return;
  }
  d = glc_dev();
  if (!d || !d->read_pixels) {
    memset(dst, 0, need);         /* headless: the documented zero result */
    return;
  }
  {
    uint8_t *tmp = (uint8_t *)glc_alloc((size_t)w * (size_t)h * 4u);
    if (!tmp) {
      memset(dst, 0, need);
      return;
    }
    memset(tmp, 0, (size_t)w * (size_t)h * 4u);
    d->read_pixels(x, y, w, h, GL_RGBA, GL_UNSIGNED_BYTE, tmp);
    {
      int row;
      for (row = 0; row < h; row++) {
        const uint8_t *src = tmp + (size_t)row * (size_t)w * 4u;
        uint8_t *o = dst + (size_t)row * (need / (uint32_t)h);
        int col;
        for (col = 0; col < w; col++) {
          uint8_t r = src[col * 4 + 0], g = src[col * 4 + 1];
          uint8_t b = src[col * 4 + 2], a = src[col * 4 + 3];
          switch (format) {
            case GL_RGBA: o[0] = r; o[1] = g; o[2] = b; o[3] = a; break;
            case GL_BGRA: o[0] = b; o[1] = g; o[2] = r; o[3] = a; break;
            case GL_RGB: o[0] = r; o[1] = g; o[2] = b; break;
            case GL_LUMINANCE: o[0] = (uint8_t)((r * 77 + g * 151 + b * 28) >> 8); break;
            case GL_ALPHA: o[0] = a; break;
            default: break;
          }
          o += pixel_bytes;
        }
      }
    }
    glc_free(tmp);
  }
}

int glc_get_error(void) {
  /* The shim never reports GL errors: the game calls glGetError 73 times and
   * several of its code paths take a "driver is broken" branch on any error.
   * Real GLES errors are logged instead (see gl_device_gles.c) and swallowed. */
  return GL_NO_ERROR;
}

/* ====================================================================== */
/* glGetString                                                            */
/* ====================================================================== */
/* Curated extension list.  Every advertised extension must be *usable through
 * the 84 statically imported entry points only*, because wglGetProcAddress
 * cannot hand the guest a callable trampoline (see README.md):
 *
 *   GL_EXT_texture_compression_s3tc  -- honoured by glTexImage2D, which is how
 *                                       this renderer uploads DXT data (the
 *                                       plug-in's own log strings say
 *                                       "glTexImage2D S3TC %dx%d").
 *   GL_EXT_bgra                      -- GL_BGRA uploads accepted.
 *
 * Deliberately absent: ARB_multitexture, ARB_vertex_program, NV_vertex_program,
 * NV_register_combiners, ATI_vertex_array_object, NV_vertex_array_range,
 * EXT_secondary_color, EXT_fog_coord, ARB_texture_cube_map,
 * EXT_texture_filter_anisotropic, EXT_texture_lod_bias, ARB_texture_compression,
 * ARB_texture_env_combine/dot3.  Each of those needs a dynamically resolved
 * entry point and the port cannot provide one yet, so the renderer must fall
 * back to its GL 1.1 fixed-function path -- the path this layer implements. */
static const char GLC_EXTENSIONS[] =
    "GL_EXT_texture_compression_s3tc GL_EXT_bgra";
static const char GLC_VENDOR[] = "Enclave port (GLES3 compatibility layer)";
static const char GLC_RENDERER[] = "Enclave GL 1.1 -> GLES 3.0 emulation";
static const char GLC_VERSION[] = "1.1.0 Enclave-GLES3";

int glc_get_string(uint32_t name, char *out, int cap) {
  const char *s = NULL;
  if (!out || cap <= 0) return -1;
  switch (name) {
    case GL_VENDOR: s = GLC_VENDOR; break;
    case GL_RENDERER: s = GLC_RENDERER; break;
    case GL_VERSION: s = GLC_VERSION; break;
    case GL_EXTENSIONS: s = GLC_EXTENSIONS; break;
    default:
      glc_warn_once(&g_warn_bad_enum, "glGetString(0x%X) unsupported", name);
      return -1;
  }
  {
    int i = 0;
    while (s[i] && i < cap - 1) { out[i] = s[i]; i++; }
    out[i] = 0;
    return i;
  }
}

/* ====================================================================== */
/* glGetIntegerv / glGetFloatv                                            */
/* ====================================================================== */
int glc_get_integerv(uint32_t pname, int *out, int cap) {
  if (!out || cap < 1) return -1;
  switch (pname) {
    case GL_VIEWPORT:
      if (cap < 4) return -1;
      memcpy(out, glc_st.a.viewport, 4 * sizeof(int));
      return 4;
    case GL_SCISSOR_BOX:
      if (cap < 4) return -1;
      memcpy(out, glc_st.a.scissor_box, 4 * sizeof(int));
      return 4;
    case GL_MATRIX_MODE: out[0] = glc_st.matrix_mode; return 1;
    case GL_MODELVIEW_STACK_DEPTH: out[0] = glc_st.mv_sp; return 1;
    case GL_PROJECTION_STACK_DEPTH: out[0] = glc_st.proj_sp; return 1;
    case GL_TEXTURE_STACK_DEPTH: out[0] = glc_st.tex_sp[glc_st.active_unit]; return 1;
    case GL_MAX_MODELVIEW_STACK_DEPTH:
    case GL_MAX_PROJECTION_STACK_DEPTH:
    case GL_MAX_TEXTURE_STACK_DEPTH:
      out[0] = GLC_MATRIX_STACK_DEPTH; return 1;
    case GL_ATTRIB_STACK_DEPTH: out[0] = g_attr_top; return 1;
    case GL_MAX_ATTRIB_STACK_DEPTH: out[0] = GLC_ATTR_STACK_DEPTH; return 1;
    case GL_MAX_CLIENT_ATTRIB_STACK_DEPTH: out[0] = 0; return 1;
    case GL_MAX_LIST_NESTING: out[0] = 64; return 1;
    case GL_LIST_INDEX: out[0] = glc_st.list_name; return 1;
    case GL_LIST_MODE: out[0] = glc_st.list_mode ? 1 : 0; return 1;
    case GL_LIST_BASE: out[0] = 0; return 1;
    case GL_DEPTH_FUNC: out[0] = glc_st.a.depth_func; return 1;
    case GL_DEPTH_WRITEMASK: out[0] = glc_st.a.depth_mask; return 1;
    case GL_DEPTH_BITS: out[0] = 24; return 1;
    case GL_STENCIL_BITS: out[0] = 8; return 1;
    case GL_RED_BITS: out[0] = 8; return 1;
    case GL_GREEN_BITS: out[0] = 8; return 1;
    case GL_BLUE_BITS: out[0] = 8; return 1;
    case GL_ALPHA_BITS: out[0] = 8; return 1;
    case GL_SUBPIXEL_BITS: out[0] = 4; return 1;
    case GL_BLEND_SRC: out[0] = glc_st.a.blend_src; return 1;
    case GL_BLEND_DST: out[0] = glc_st.a.blend_dst; return 1;
    case GL_CULL_FACE_MODE: out[0] = glc_st.a.cull_mode; return 1;
    case GL_FRONT_FACE: out[0] = glc_st.a.front_face; return 1;
    case GL_ALPHA_TEST_FUNC: out[0] = glc_st.a.alpha_func; return 1;
    case GL_STENCIL_FUNC: out[0] = glc_st.a.stencil_func; return 1;
    case GL_STENCIL_REF: out[0] = glc_st.a.stencil_ref; return 1;
    case GL_STENCIL_VALUE_MASK: out[0] = glc_st.a.stencil_value_mask; return 1;
    case GL_STENCIL_WRITEMASK: out[0] = glc_st.a.stencil_mask; return 1;
    case GL_STENCIL_CLEAR_VALUE: out[0] = glc_st.a.clear_stencil; return 1;
    case GL_SHADE_MODEL: out[0] = glc_st.a.shade_model; return 1;
    case GL_FOG_MODE: out[0] = glc_st.a.fog_mode; return 1;
    case GL_MAX_TEXTURE_SIZE: out[0] = 4096; return 1;
    case GL_MAX_TEXTURE_UNITS: out[0] = 1; return 1;
    case GL_MAX_LIGHTS: out[0] = GLC_MAX_LIGHTS; return 1;
    case GL_MAX_CLIP_PLANES: out[0] = 0; return 1;
    case GL_MAX_ELEMENTS_VERTICES: out[0] = 65536; return 1;
    case GL_MAX_ELEMENTS_INDICES: out[0] = 65536; return 1;
    case GL_MAX_VIEWPORT_DIMS:
      if (cap < 2) return -1;
      out[0] = 4096; out[1] = 4096; return 2;
    case GL_TEXTURE_BINDING_2D:
      out[0] = (int)glc_st.a.bound_tex[glc_st.active_unit];
      return 1;
    case GL_TEXTURE_BINDING_1D:
    case GL_TEXTURE_BINDING_3D:
    case GL_TEXTURE_BINDING_CUBE_MAP:
      out[0] = 0; return 1;
    case GL_ACTIVE_TEXTURE:
      out[0] = (int)(GL_TEXTURE0 + glc_st.active_unit);
      return 1;
    case GL_PACK_ALIGNMENT: out[0] = glc_st.pack_alignment; return 1;
    case GL_UNPACK_ALIGNMENT: out[0] = glc_st.unpack_alignment; return 1;
    case GL_POLYGON_MODE:
      if (cap < 2) return -1;
      out[0] = glc_st.a.poly_front_mode; out[1] = glc_st.a.poly_back_mode;
      return 2;
    case GL_DOUBLEBUFFER: out[0] = 1; return 1;
    case GL_STEREO: out[0] = 0; return 1;
    case GL_LINE_WIDTH: out[0] = (int)glc_st.a.line_width; return 1;
    case GL_CURRENT_COLOR:
      if (cap < 4) return -1;
      for (int i = 0; i < 4; i++) out[i] = (int)(glc_st.cur_color[i] * 255.0f);
      return 4;
    default:
      glc_warn_once(&g_warn_bad_enum, "glGetIntegerv(0x%X) unsupported", pname);
      return -1;
  }
}

int glc_get_floatv(uint32_t pname, float *out, int cap) {
  if (!out || cap < 1) return -1;
  switch (pname) {
    case GL_MODELVIEW_MATRIX:
      if (cap < 16) return -1;
      memcpy(out, glc_st.mv, 16 * sizeof(float));
      return 16;
    case GL_PROJECTION_MATRIX:
      if (cap < 16) return -1;
      memcpy(out, glc_st.proj, 16 * sizeof(float));
      return 16;
    case GL_TEXTURE_MATRIX:
      if (cap < 16) return -1;
      memcpy(out, glc_st.tex[glc_st.active_unit], 16 * sizeof(float));
      return 16;
    case GL_VIEWPORT:
      if (cap < 4) return -1;
      for (int i = 0; i < 4; i++) out[i] = (float)glc_st.a.viewport[i];
      return 4;
    case GL_DEPTH_RANGE:
      if (cap < 2) return -1;
      out[0] = glc_st.a.depth_range[0];
      out[1] = glc_st.a.depth_range[1];
      return 2;
    case GL_COLOR_CLEAR_VALUE:
      if (cap < 4) return -1;
      memcpy(out, glc_st.a.clear_color, 4 * sizeof(float));
      return 4;
    case GL_DEPTH_CLEAR_VALUE: out[0] = glc_st.a.clear_depth; return 1;
    case GL_ALPHA_TEST_REF: out[0] = glc_st.a.alpha_ref; return 1;
    case GL_CURRENT_COLOR:
      if (cap < 4) return -1;
      memcpy(out, glc_st.cur_color, 4 * sizeof(float));
      return 4;
    case GL_CURRENT_NORMAL:
      if (cap < 3) return -1;
      memcpy(out, glc_st.cur_normal, 3 * sizeof(float));
      return 3;
    case GL_CURRENT_RASTER_POSITION:
      if (cap < 4) return -1;
      memcpy(out, glc_st.raster_pos, 4 * sizeof(float));
      return 4;
    case GL_FOG_START: out[0] = glc_st.a.fog_start; return 1;
    case GL_FOG_END: out[0] = glc_st.a.fog_end; return 1;
    case GL_FOG_DENSITY: out[0] = glc_st.a.fog_density; return 1;
    case GL_FOG_COLOR:
      if (cap < 4) return -1;
      memcpy(out, glc_st.a.fog_color, 4 * sizeof(float));
      return 4;
    case GL_LINE_WIDTH: out[0] = glc_st.a.line_width; return 1;
    case GL_POINT_SIZE: out[0] = glc_st.a.point_size; return 1;
    case GL_MAX_TEXTURE_SIZE: out[0] = 4096.0f; return 1;
    case GL_LINE_WIDTH_RANGE:
    case GL_ALIASED_LINE_WIDTH_RANGE:
      if (cap < 2) return -1;
      out[0] = 1.0f; out[1] = 8.0f; return 2;
    case GL_POINT_SIZE_RANGE:
      if (cap < 2) return -1;
      out[0] = 1.0f; out[1] = 8.0f; return 2;
    default:
      glc_warn_once(&g_warn_bad_enum, "glGetFloatv(0x%X) unsupported", pname);
      return -1;
  }
}

/* ====================================================================== */
/* glGetTexLevelParameteriv is implemented in gl_texture.c                 */
/* ====================================================================== */

/* ====================================================================== */
/* State application                                                      */
/* ====================================================================== */
static void apply_cap(const glc_backend *d, uint32_t cap, int on) {
  int i;
  for (i = 0; i < g_applied.count; i++) {
    if (g_applied.cap[i] == cap) {
      if (g_applied.on[i] == (int8_t)on) return;
      g_applied.on[i] = (int8_t)on;
      if (!cap_is_mapped(cap)) return;
      if (on) { if (d->enable) d->enable(cap); }
      else    { if (d->disable) d->disable(cap); }
      return;
    }
  }
  if (g_applied.count < GLC_MAX_CAPS) {
    g_applied.cap[g_applied.count] = cap;
    g_applied.on[g_applied.count] = (int8_t)on;
    g_applied.count++;
  }
  if (!cap_is_mapped(cap)) return;
  if (on) { if (d->enable) d->enable(cap); }
  else    { if (d->disable) d->disable(cap); }
}

void glc_apply_state(void) {
  const glc_backend *d = glc_dev();
  int i;
  if (!d) return;

  /* capabilities */
  for (i = 0; i < GLC_MAX_CAPS; i++) {
    if (glc_st.a.caps[i].used)
      apply_cap(d, glc_st.a.caps[i].cap, glc_st.a.caps[i].on);
  }

  if (d->depth_func) d->depth_func((unsigned)glc_st.a.depth_func);
  if (d->depth_mask) d->depth_mask(glc_st.a.depth_mask);
  if (d->depth_range) d->depth_range(glc_st.a.depth_range[0],
                                     glc_st.a.depth_range[1]);
  if (d->blend_func) d->blend_func((unsigned)glc_st.a.blend_src,
                                   (unsigned)glc_st.a.blend_dst);
  if (d->blend_equation) d->blend_equation((unsigned)glc_st.a.blend_eq);
  if (d->cull_face) d->cull_face((unsigned)glc_st.a.cull_mode);
  if (d->front_face) d->front_face((unsigned)glc_st.a.front_face);
  if (d->color_mask) d->color_mask(glc_st.a.color_mask[0], glc_st.a.color_mask[1],
                                   glc_st.a.color_mask[2], glc_st.a.color_mask[3]);
  if (d->scissor) d->scissor(glc_st.a.scissor_box[0], glc_st.a.scissor_box[1],
                             glc_st.a.scissor_box[2], glc_st.a.scissor_box[3]);
  if (d->viewport) d->viewport(glc_st.a.viewport[0], glc_st.a.viewport[1],
                               glc_st.a.viewport[2], glc_st.a.viewport[3]);
  if (d->clear_color) d->clear_color(glc_st.a.clear_color[0],
                                     glc_st.a.clear_color[1],
                                     glc_st.a.clear_color[2],
                                     glc_st.a.clear_color[3]);
  if (d->clear_depth) d->clear_depth(glc_st.a.clear_depth);
  if (d->clear_stencil) d->clear_stencil(glc_st.a.clear_stencil);
  if (d->stencil_mask) d->stencil_mask((unsigned)glc_st.a.stencil_mask);
  if (d->stencil_func) d->stencil_func((unsigned)glc_st.a.stencil_func,
                                       glc_st.a.stencil_ref,
                                       (unsigned)glc_st.a.stencil_value_mask);
  if (d->stencil_op) d->stencil_op((unsigned)glc_st.a.stencil_fail,
                                   (unsigned)glc_st.a.stencil_zfail,
                                   (unsigned)glc_st.a.stencil_zpass);
  if (d->line_width) d->line_width(glc_st.a.line_width);
}
