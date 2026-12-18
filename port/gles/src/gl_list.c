/* gl_list.c -- display lists.
 *
 * GLES has no display lists, and the engine uses them (glNewList/glCallList
 * are among the imported entry points, 2 call sites each).  A list here is a
 * linear op log: every guest-facing state/geometry entry point appends a small
 * record (op + up to 3 ints + up to 8 floats) while list_mode is set, and
 * glCallList() replays the log through the same glc_* functions the guest
 * calls.  Replay therefore costs the same as re-issuing the calls, which is
 * exactly the semantics the engine expects, minus the GPU-side optimisation a
 * real driver would do.
 *
 * Nested lists and GL_COMPILE_AND_EXECUTE are supported; a list compiled while
 * another is being recorded is an error in GL and is reported once here.
 */
#include "gl_compat.h"

typedef struct glc_list_op {
  int16_t op;
  int16_t nf;
  int32_t a, b, c;
  float f[8];
} glc_list_op;

typedef struct glc_list {
  int used;
  uint32_t id;
  glc_list_op *ops;
  int count, cap;
} glc_list;

static glc_list *g_lists[GLC_MAX_DISPLAY_LISTS];
static int g_recording;            /* compiling into a list right now */
static glc_list *g_cur;
static int g_warn_nested, g_warn_full, g_warn_missing, g_warn_oom;

int glc_list_is_recording(void) { return g_recording; }

static glc_list *list_find(uint32_t id, int create) {
  int i, free_slot = -1;
  for (i = 0; i < GLC_MAX_DISPLAY_LISTS; i++) {
    if (g_lists[i]) {
      if (g_lists[i]->id == id) return g_lists[i];
    } else if (free_slot < 0) {
      free_slot = i;
    }
  }
  if (!create || free_slot < 0) return NULL;
  {
    glc_list *l = (glc_list *)glc_alloc(sizeof(glc_list));
    if (!l) {
      glc_warn_once(&g_warn_oom, "display list allocation failed");
      return NULL;
    }
    memset(l, 0, sizeof *l);
    l->used = 1;
    l->id = id;
    g_lists[free_slot] = l;
    return l;
  }
}

void glc_display_list_reset(void) {
  int i;
  for (i = 0; i < GLC_MAX_DISPLAY_LISTS; i++) {
    if (g_lists[i]) {
      if (g_lists[i]->ops) glc_free(g_lists[i]->ops);
      glc_free(g_lists[i]);
      g_lists[i] = NULL;
    }
  }
  g_recording = 0;
  g_cur = NULL;
}

void glc_list_record(int op, int a, int b, int c, const float *f, int nf) {
  glc_list_op *r;
  glc_list *l = g_cur;
  int i;
  if (!g_recording || !l) return;
  if (l->count >= l->cap) {
    int want = l->cap ? l->cap * 2 : 64;
    glc_list_op *np;
    if (want > GLC_LIST_MAX_OPS) want = GLC_LIST_MAX_OPS;
    if (l->count >= want) {
      glc_warn_once(&g_warn_full, "display list %u: %d-op limit reached",
                    l->id, GLC_LIST_MAX_OPS);
      return;
    }
    np = (glc_list_op *)glc_realloc(l->ops, (size_t)want * sizeof(glc_list_op));
    if (!np) {
      glc_warn_once(&g_warn_oom, "display list grow failed");
      return;
    }
    l->ops = np;
    l->cap = want;
  }
  r = &l->ops[l->count++];
  r->op = (int16_t)op;
  r->nf = (int16_t)(nf > 8 ? 8 : nf);
  r->a = a;
  r->b = b;
  r->c = c;
  for (i = 0; i < 8; i++) r->f[i] = (f && i < nf) ? f[i] : 0.0f;
}

void glc_new_list(uint32_t id, uint32_t mode) {
  static int warn_mode;
  glc_list *l;
  if (g_recording) {
    glc_warn_once(&g_warn_nested,
                  "glNewList(%u) while compiling list %u: ignored", id,
                  g_cur ? g_cur->id : 0);
    return;
  }
  if (id == 0) {
    glc_warn_once(&g_warn_missing, "glNewList(0): reserved id, ignored");
    return;
  }
  if (mode != GL_COMPILE && mode != GL_COMPILE_AND_EXECUTE) {
    glc_warn_once(&warn_mode, "glNewList(mode 0x%X) treated as GL_COMPILE",
                  mode);
    mode = GL_COMPILE;
  }
  l = list_find(id, 1);
  if (!l) {
    glc_warn_once(&g_warn_full, "glNewList(%u): list table full", id);
    return;
  }
  l->count = 0;                    /* redefining a list frees the old body */
  g_cur = l;
  g_recording = 1;
  glc_st.list_mode = (mode == GL_COMPILE_AND_EXECUTE) ? 2 : 1;
  glc_st.list_name = (int)id;
}

void glc_end_list(void) {
  if (!g_recording) {
    glc_warn_once(&g_warn_missing, "glEndList without glNewList ignored");
    return;
  }
  if (glc_st.list_mode == 2) {
    /* GL_COMPILE_AND_EXECUTE: the calls already ran while recording. */
  }
  g_recording = 0;
  g_cur = NULL;
  glc_st.list_mode = 0;
  glc_st.list_name = 0;
}

/* The body of glCallList: replay.  Defined after the glc_* helpers it uses. */
static void replay_list(glc_list *l);

void glc_call_list(uint32_t id) {
  glc_list *l;
  if (g_recording) {
    /* Nested lists are legal in GL: record the call for replay time. */
    glc_list_record(41 /*GLL_CALLLIST*/, (int)id, 0, 0, NULL, 0);
    return;
  }
  if (id == 0) {
    glc_warn_once(&g_warn_missing, "glCallList(0) ignored");
    return;
  }
  l = list_find(id, 0);
  if (!l) {
    glc_warn_once(&g_warn_missing, "glCallList(%u): no such list", id);
    return;
  }
  replay_list(l);
}

void glc_delete_lists(uint32_t first, int count) {
  int i;
  if (count < 0) return;
  for (i = 0; i < count; i++) {
    glc_list *l = list_find(first + (uint32_t)i, 0);
    int k;
    if (!l) continue;
    for (k = 0; k < GLC_MAX_DISPLAY_LISTS; k++)
      if (g_lists[k] == l) g_lists[k] = NULL;
    if (l->ops) glc_free(l->ops);
    glc_free(l);
  }
}

/* ---------------------------------------------------------------------- */
/* Replay                                                                 */
/* ---------------------------------------------------------------------- */
static void replay_list(glc_list *l) {
  int i;
  int save_mode = glc_st.list_mode;
  int save_name = glc_st.list_name;
  if (!l) return;
  if (glc_st.call_depth > 32) {
    glc_warn_once(&g_warn_nested, "glCallList: nesting deeper than 32, cut");
    return;
  }
  glc_st.call_depth++;
  glc_st.list_mode = 0;            /* replay must not re-record */
  glc_stat_list_call();
  for (i = 0; i < l->count; i++) {
    const glc_list_op *r = &l->ops[i];
    switch (r->op) {
      case GLL_BEGIN: glc_begin((uint32_t)r->a); break;
      case GLL_END: glc_end(); break;
      case GLL_VERTEX2F: glc_vertex2f(r->f[0], r->f[1]); break;
      case GLL_VERTEX3F: glc_vertex3f(r->f[0], r->f[1], r->f[2]); break;
      case GLL_VERTEX3FV: glc_vertex3f(r->f[0], r->f[1], r->f[2]); break;
      case GLL_VERTEX4F:
        glc_vertex4f(r->f[0], r->f[1], r->f[2], r->f[3]);
        break;
      case GLL_NORMAL3F: glc_normal3f(r->f[0], r->f[1], r->f[2]); break;
      case GLL_NORMAL3FV: glc_normal3f(r->f[0], r->f[1], r->f[2]); break;
      case GLL_COLOR3F: glc_color3f(r->f[0], r->f[1], r->f[2]); break;
      case GLL_COLOR4F:
        glc_color4f(r->f[0], r->f[1], r->f[2], r->f[3]);
        break;
      case GLL_COLOR4UB:
        glc_color4ub((uint8_t)r->a, (uint8_t)r->b, (uint8_t)r->c,
                     (uint8_t)r->f[0]);
        break;
      case GLL_TEXCOORD2F: glc_tex_coord2f(r->f[0], r->f[1]); break;
      case GLL_TEXCOORD2FV: glc_tex_coord2f(r->f[0], r->f[1]); break;
      case GLL_TEXCOORD3FV: glc_tex_coord3fv(r->f); break;
      case GLL_TEXCOORD4FV: glc_tex_coord4fv(r->f); break;
      case GLL_MATRIXMODE: glc_matrix_mode((uint32_t)r->a); break;
      case GLL_LOADIDENTITY: glc_load_identity(); break;
      case GLL_LOADMATRIXF: glc_load_matrixf(r->f); break;
      case GLL_MULTMATRIXF: glc_mult_matrixf(r->f); break;
      case GLL_PUSHMATRIX: glc_push_matrix(); break;
      case GLL_POPMATRIX: glc_pop_matrix(); break;
      case GLL_TRANSLATEF: glc_translatef(r->f[0], r->f[1], r->f[2]); break;
      case GLL_ROTATEF:
        glc_rotatef(r->f[0], r->f[1], r->f[2], r->f[3]);
        break;
      case GLL_SCALEF: glc_scalef(r->f[0], r->f[1], r->f[2]); break;
      case GLL_FRUSTUM:
        glc_frustum(r->f[0], r->f[1], r->f[2], r->f[3], r->f[4], r->f[5]);
        break;
      case GLL_ORTHO:
        glc_ortho(r->f[0], r->f[1], r->f[2], r->f[3], r->f[4], r->f[5]);
        break;
      case GLL_ENABLE: glc_enable((uint32_t)r->a); break;
      case GLL_DISABLE: glc_disable((uint32_t)r->a); break;
      case GLL_BINDTEXTURE: glc_bind_texture((uint32_t)r->a, (uint32_t)r->b); break;
      case GLL_TEXENVI:
        glc_tex_envi((uint32_t)r->a, (uint32_t)r->b, r->c);
        break;
      case GLL_TEXENVFV:
        glc_tex_envfv((uint32_t)r->a, (uint32_t)r->b, r->f);
        break;
      case GLL_MATERIALFV:
        glc_materialfv((uint32_t)r->a, (uint32_t)r->b, r->f);
        break;
      case GLL_LIGHTFV:
        glc_lightfv((uint32_t)r->a, (uint32_t)r->b, r->f);
        break;
      case GLL_LIGHTF:
        glc_lightf((uint32_t)r->a, (uint32_t)r->b, r->f[0]);
        break;
      case GLL_LIGHTMODELFV:
        glc_light_modelfv((uint32_t)r->a, r->f);
        break;
      case GLL_FOGF: glc_fogf((uint32_t)r->a, r->f[0]); break;
      case GLL_FOGFV: glc_fogfv((uint32_t)r->a, r->f); break;
      case GLL_FOGI: glc_fogi((uint32_t)r->a, r->b); break;
      case GLL_FOGIV: glc_fogiv((uint32_t)r->a, (const int *)&r->a); break;
      case GLL_POLYGONMODE:
        glc_polygon_mode((uint32_t)r->a, (uint32_t)r->b);
        break;
      case GLL_SHADEMODEL: glc_shade_model((uint32_t)r->a); break;
      case GLL_DEPTHMASK: glc_depth_mask(r->a); break;
      case GLL_ALPHAFUNC: glc_alpha_func((uint32_t)r->a, r->f[0]); break;
      case GLL_BLENDFUNC:
        glc_blend_func((uint32_t)r->a, (uint32_t)r->b);
        break;
      case GLL_PUSHATTRIB: glc_push_attrib((uint32_t)r->a); break;
      case GLL_POPATTRIB: glc_pop_attrib(); break;
      case GLL_CALLLIST: glc_call_list((uint32_t)r->a); break;
      case GLL_RASTERPOS: glc_raster_pos2i(r->a, r->b); break;
      case GLL_SCISSOR: glc_scissor(r->a, r->b, r->c, (int)r->f[0]); break;
      case GLL_VIEWPORT: glc_viewport(r->a, r->b, r->c, (int)r->f[0]); break;
      case GLL_COLORMASK:
        glc_color_mask(r->a, r->b, r->c, (int)r->f[0]);
        break;
      case GLL_FRONTFACE: glc_front_face((uint32_t)r->a); break;
      case GLL_CULLFACE: glc_cull_face((uint32_t)r->a); break;
      case GLL_DEPTHFUNC: glc_depth_func((uint32_t)r->a); break;
      case GLL_TEXPARAMETERI:
        glc_tex_parameteri((uint32_t)r->a, (uint32_t)r->b, r->c);
        break;
      case GLL_TEXPARAMETERF:
        glc_tex_parameterf((uint32_t)r->a, (uint32_t)r->b, r->f[0]);
        break;
      default:
        break;
    }
  }
  glc_st.list_mode = save_mode;
  glc_st.list_name = save_name;
  glc_st.call_depth--;
}
