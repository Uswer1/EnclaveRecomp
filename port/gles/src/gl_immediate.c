/* gl_immediate.c -- matrix stacks, the vertex accumulator (glBegin/glEnd and
 * client vertex arrays), display lists and the glDrawPixels approximation.
 *
 * Batching model
 * --------------
 * Immediate-mode calls never touch GL.  Vertices accumulate in ONE interleaved
 * buffer (glc_vertex) split into three primitive segments (triangles, lines,
 * points) and are handed to the GPU by glc_flush_batch(), which issues at most
 * one glDrawArrays per segment for the whole batch.  A batch ends when:
 *
 *   - a state change that affects rasterisation lands (each setter calls
 *     glc_flush_batch() *before* mutating the shadow, so the batch is drawn with
 *     the state it was built under),
 *   - the batch is full,
 *   - glDrawElements/glDrawArrays (a discrete draw) is issued,
 *   - the frame ends or glFinish/glFlush/glClear/present is called.
 *
 * Quad and polygon primitives are triangulated while they are submitted (a
 * 4-vertex quad becomes two triangles with the quad's winding preserved), so
 * the GPU only ever sees GL_TRIANGLES/GL_LINES/GL_POINTS.
 */
#include "gl_compat.h"
#include "surface_gate.h"   /* log-only plausibility gate (win32/include) */

/* ====================================================================== */
/* Matrix math (column-major, identical layout to GL)                     */
/* ====================================================================== */
void glc_mat4_identity(float m[16]) {
  int i;
  for (i = 0; i < 16; i++) m[i] = (i % 5 == 0) ? 1.0f : 0.0f;
}

/* out = a * b  (column-major: element (row r, col c) at [c*4+r]) */
void glc_mat4_multiply(float out[16], const float a[16], const float b[16]) {
  float t[16];
  int r, c, k;
  for (c = 0; c < 4; c++) {
    for (r = 0; r < 4; r++) {
      float s = 0.0f;
      for (k = 0; k < 4; k++) s += a[k * 4 + r] * b[c * 4 + k];
      t[c * 4 + r] = s;
    }
  }
  for (r = 0; r < 16; r++) out[r] = t[r];
}

void glc_mat4_transform_point(const float m[16], const float in[4], float out[4]) {
  float t[4];
  int r;
  for (r = 0; r < 4; r++)
    t[r] = m[0 * 4 + r] * in[0] + m[1 * 4 + r] * in[1] + m[2 * 4 + r] * in[2] +
           m[3 * 4 + r] * in[3];
  for (r = 0; r < 4; r++) out[r] = t[r];
}

/* ====================================================================== */
/* Matrix stacks                                                          */
/* ====================================================================== */
static float *cur_matrix(void) {
  switch (glc_st.matrix_mode) {
    case GL_PROJECTION: return glc_st.proj;
    case GL_TEXTURE:
      if (glc_st.active_unit < GLC_MAX_TEXTURE_UNITS)
        return glc_st.tex[glc_st.active_unit];
      return glc_st.tex[0];
    case GL_MODELVIEW:
    default: return glc_st.mv;
  }
}

int glc_matrix_mode_get(void) { return glc_st.matrix_mode; }

void glc_matrix_mode(uint32_t mode) {
  if (mode != GL_MODELVIEW && mode != GL_PROJECTION && mode != GL_TEXTURE) {
    static int warn;
    glc_warn_once(&warn, "glMatrixMode(0x%X) ignored", mode);
    return;
  }
  GLC_LIST_ONLY(GLL_MATRIXMODE, (int)mode, 0, 0, NULL, 0);
  glc_st.matrix_mode = (int)mode;
  glc_st.a.matrix_mode = (int)mode;
}

void glc_matrix_reset(void) {
  int i, u;
  glc_mat4_identity(glc_st.mv);
  glc_mat4_identity(glc_st.proj);
  for (u = 0; u < GLC_MAX_TEXTURE_UNITS; u++) glc_mat4_identity(glc_st.tex[u]);
  glc_st.mv_sp = glc_st.proj_sp = 0;
  for (u = 0; u < GLC_MAX_TEXTURE_UNITS; u++) glc_st.tex_sp[u] = 0;
  for (i = 0; i < GLC_MATRIX_STACK_DEPTH; i++) {
    glc_mat4_identity(glc_st.mv_stack[i]);
    glc_mat4_identity(glc_st.proj_stack[i]);
    for (u = 0; u < GLC_MAX_TEXTURE_UNITS; u++)
      glc_mat4_identity(glc_st.tex_stack[u][i]);
  }
  glc_shader_mark_dirty(1u << 0);
}

void glc_load_identity(void) {
  GLC_LIST_ONLY(GLL_LOADIDENTITY, 0, 0, 0, NULL, 0);
  glc_mat4_identity(cur_matrix());
  glc_shader_mark_dirty(1u);
}

void glc_load_matrixf(const float *m) {
  int i;
  if (!m) return;
  GLC_LIST_ONLY(GLL_LOADMATRIXF, 0, 0, 0, m, 16);
  for (i = 0; i < 16; i++) cur_matrix()[i] = m[i];
  glc_shader_mark_dirty(1u);
}

void glc_mult_matrixf(const float *m) {
  if (!m) return;
  GLC_LIST_ONLY(GLL_MULTMATRIXF, 0, 0, 0, m, 16);
  glc_mat4_multiply(cur_matrix(), cur_matrix(), m);
  glc_shader_mark_dirty(1u);
}

void glc_push_matrix(void) {
  GLC_LIST_ONLY(GLL_PUSHMATRIX, 0, 0, 0, NULL, 0);
  switch (glc_st.matrix_mode) {
    case GL_PROJECTION:
      if (glc_st.proj_sp >= GLC_MATRIX_STACK_DEPTH) {
        static int warn;
        glc_warn_once(&warn, "glPushMatrix: projection stack overflow");
        return;
      }
      memcpy(glc_st.proj_stack[glc_st.proj_sp++], glc_st.proj, sizeof glc_st.proj);
      break;
    case GL_TEXTURE: {
      int u = glc_st.active_unit;
      if (u >= GLC_MAX_TEXTURE_UNITS) u = 0;
      if (glc_st.tex_sp[u] >= GLC_MATRIX_STACK_DEPTH) {
        static int warn;
        glc_warn_once(&warn, "glPushMatrix: texture stack overflow");
        return;
      }
      memcpy(glc_st.tex_stack[u][glc_st.tex_sp[u]++], glc_st.tex[u],
             sizeof glc_st.tex[u]);
      break;
    }
    default:
      if (glc_st.mv_sp >= GLC_MATRIX_STACK_DEPTH) {
        static int warn;
        glc_warn_once(&warn, "glPushMatrix: modelview stack overflow");
        return;
      }
      memcpy(glc_st.mv_stack[glc_st.mv_sp++], glc_st.mv, sizeof glc_st.mv);
      break;
  }
}

void glc_pop_matrix(void) {
  GLC_LIST_ONLY(GLL_POPMATRIX, 0, 0, 0, NULL, 0);
  switch (glc_st.matrix_mode) {
    case GL_PROJECTION:
      if (glc_st.proj_sp <= 0) {
        static int warn;
        glc_warn_once(&warn, "glPopMatrix: projection stack underflow");
        return;
      }
      memcpy(glc_st.proj, glc_st.proj_stack[--glc_st.proj_sp], sizeof glc_st.proj);
      break;
    case GL_TEXTURE: {
      int u = glc_st.active_unit;
      if (u >= GLC_MAX_TEXTURE_UNITS) u = 0;
      if (glc_st.tex_sp[u] <= 0) {
        static int warn;
        glc_warn_once(&warn, "glPopMatrix: texture stack underflow");
        return;
      }
      memcpy(glc_st.tex[u], glc_st.tex_stack[u][--glc_st.tex_sp[u]],
             sizeof glc_st.tex[u]);
      break;
    }
    default:
      if (glc_st.mv_sp <= 0) {
        static int warn;
        glc_warn_once(&warn, "glPopMatrix: modelview stack underflow");
        return;
      }
      memcpy(glc_st.mv, glc_st.mv_stack[--glc_st.mv_sp], sizeof glc_st.mv);
      break;
  }
  glc_shader_mark_dirty(1u);
}

int glc_matrix_stack_depth(uint32_t mode) {
  switch (mode) {
    case GL_PROJECTION: return glc_st.proj_sp;
    case GL_TEXTURE:
      return glc_st.tex_sp[glc_st.active_unit < GLC_MAX_TEXTURE_UNITS
                               ? glc_st.active_unit : 0];
    default: return glc_st.mv_sp;
  }
}

void glc_get_matrix(uint32_t mode, float out[16]) {
  if (!out) return;
  switch (mode) {
    case GL_PROJECTION: memcpy(out, glc_st.proj, 16 * sizeof(float)); break;
    case GL_TEXTURE:
      memcpy(out, glc_st.tex[glc_st.active_unit < GLC_MAX_TEXTURE_UNITS
                                 ? glc_st.active_unit : 0],
             16 * sizeof(float));
      break;
    default: memcpy(out, glc_st.mv, 16 * sizeof(float)); break;
  }
}

void glc_get_mvp(float out[16]) {
  glc_mat4_multiply(out, glc_st.proj, glc_st.mv);
}

void glc_translatef(float x, float y, float z) {
  float m[16];
  float rec[3];
  rec[0] = x; rec[1] = y; rec[2] = z;
  GLC_LIST_ONLY(GLL_TRANSLATEF, 0, 0, 0, rec, 3);
  glc_mat4_identity(m);
  m[12] = x;
  m[13] = y;
  m[14] = z;
  glc_mat4_multiply(cur_matrix(), cur_matrix(), m);
  glc_shader_mark_dirty(1u);
}

void glc_rotatef(float angle_deg, float x, float y, float z) {
  float m[16];
  float rec[4];
  rec[0] = angle_deg; rec[1] = x; rec[2] = y; rec[3] = z;
  GLC_LIST_ONLY(GLL_ROTATEF, 0, 0, 0, rec, 4);
  float len = x * x + y * y + z * z;
  float c, s, t, inv;
  if (len < 1e-20f) return;
  {
    /* no libm: normalise with a Newton step on rsqrt */
    float r = len;
    int i;
    for (i = 0; i < 6; i++) r = 0.5f * (r + len / r);   /* sqrt(len) */
    inv = 1.0f / r;
  }
  x *= inv; y *= inv; z *= inv;
  {
    /* angle in radians, sin/cos from a truncated series (|a| reduced) so the
     * layer needs no libm on the freestanding host build. */
    float rad = angle_deg * 0.017453292519943295f;
    float a = rad;
    float a2, sn, cs;
    /* reduce to [-pi, pi] */
    while (a > 3.14159265358979323846f) a -= 6.28318530717958647692f;
    while (a < -3.14159265358979323846f) a += 6.28318530717958647692f;
    a2 = a * a;
    sn = a * (1.0f - a2 / 6.0f * (1.0f - a2 / 20.0f * (1.0f - a2 / 42.0f)));
    cs = 1.0f - a2 / 2.0f * (1.0f - a2 / 12.0f * (1.0f - a2 / 30.0f));
    c = cs;
    s = sn;
  }
  t = 1.0f - c;
  glc_mat4_identity(m);
  m[0] = t * x * x + c;
  m[1] = t * x * y + s * z;
  m[2] = t * x * z - s * y;
  m[4] = t * x * y - s * z;
  m[5] = t * y * y + c;
  m[6] = t * y * z + s * x;
  m[8] = t * x * z + s * y;
  m[9] = t * y * z - s * x;
  m[10] = t * z * z + c;
  glc_mat4_multiply(cur_matrix(), cur_matrix(), m);
  glc_shader_mark_dirty(1u);
}

void glc_scalef(float x, float y, float z) {
  float m[16];
  float rec[3];
  rec[0] = x; rec[1] = y; rec[2] = z;
  GLC_LIST_ONLY(GLL_SCALEF, 0, 0, 0, rec, 3);
  glc_mat4_identity(m);
  m[0] = x;
  m[5] = y;
  m[10] = z;
  glc_mat4_multiply(cur_matrix(), cur_matrix(), m);
  glc_shader_mark_dirty(1u);
}

void glc_frustum(double l, double r, double b, double t, double n, double f) {
  float m[16];
  float rec[6];
  rec[0] = (float)l; rec[1] = (float)r; rec[2] = (float)b;
  rec[3] = (float)t; rec[4] = (float)n; rec[5] = (float)f;
  GLC_LIST_ONLY(GLL_FRUSTUM, 0, 0, 0, rec, 6);
  double rl = r - l, tb = t - b, fn = f - n;
  if (rl == 0.0 || tb == 0.0 || fn == 0.0 || n <= 0.0) {
    static int warn;
    glc_warn_once(&warn, "glFrustum: degenerate frustum ignored");
    return;
  }
  glc_mat4_identity(m);
  m[0] = (float)(2.0 * n / rl);
  m[5] = (float)(2.0 * n / tb);
  m[8] = (float)((r + l) / rl);
  m[9] = (float)((t + b) / tb);
  m[10] = (float)(-(f + n) / fn);
  m[11] = -1.0f;
  m[14] = (float)(-2.0 * f * n / fn);
  m[15] = 0.0f;                     /* GL's frustum is not affine */
  glc_mat4_multiply(cur_matrix(), cur_matrix(), m);
  glc_shader_mark_dirty(1u);
}

void glc_ortho(double l, double r, double b, double t, double n, double f) {
  float m[16];
  float rec[6];
  rec[0] = (float)l; rec[1] = (float)r; rec[2] = (float)b;
  rec[3] = (float)t; rec[4] = (float)n; rec[5] = (float)f;
  GLC_LIST_ONLY(GLL_ORTHO, 0, 0, 0, rec, 6);
  double rl = r - l, tb = t - b, fn = f - n;
  if (rl == 0.0 || tb == 0.0 || fn == 0.0) {
    static int warn;
    glc_warn_once(&warn, "glOrtho: degenerate ortho ignored");
    return;
  }
  glc_mat4_identity(m);
  m[0] = (float)(2.0 / rl);
  m[5] = (float)(2.0 / tb);
  m[10] = (float)(-2.0 / fn);
  m[12] = (float)(-(r + l) / rl);
  m[13] = (float)(-(t + b) / tb);
  m[14] = (float)(-(f + n) / fn);
  glc_mat4_multiply(cur_matrix(), cur_matrix(), m);
  glc_shader_mark_dirty(1u);
}

/* ====================================================================== */
/* Vertex accumulator                                                     */
/* ====================================================================== */
typedef struct glc_seg {
  int start;      /* first vertex                                */
  int count;      /* vertex count                                */
  int mode;       /* GL_TRIANGLES / GL_LINES / GL_POINTS         */
} glc_seg;

static glc_vertex *g_vbuf;
static int g_vcap, g_vcount;
static glc_seg *g_segs;
static int g_segcap, g_segcount;
static uint32_t g_begin_mode;
static int g_in_begin;
static int g_prim_n;              /* vertices seen in the current primitive   */
static glc_vertex g_ring[4];      /* recent vertices for strips/fans/quads    */
static int g_warn_begin_nest, g_warn_oom, g_warn_bad_mode, g_warn_vertex_no_begin;
static glc_vertex g_cur;          /* current attribute bundle                */

int glc_in_begin(void) { return g_in_begin; }
int glc_batch_vertex_count(void) { return g_vcount; }

static int vbuf_reserve(int extra) {
  if (g_vcount + extra <= g_vcap) return 1;
  {
    int want = g_vcap ? g_vcap : 1024;
    glc_vertex *nv;
    while (want < g_vcount + extra) want *= 2;
    if (want > GLC_VERTEX_BATCH * 4) want = GLC_VERTEX_BATCH * 4;
    if (want < g_vcount + extra) return 0;
    nv = (glc_vertex *)glc_realloc(g_vbuf, (size_t)want * sizeof(glc_vertex));
    if (!nv) {
      glc_warn_once(&g_warn_oom, "vertex buffer allocation failed");
      return 0;
    }
    g_vbuf = nv;
    g_vcap = want;
  }
  return 1;
}

static int seg_reserve(int extra) {
  if (g_segcount + extra <= g_segcap) return 1;
  {
    int want = g_segcap ? g_segcap * 2 : 64;
    glc_seg *ns;
    while (want < g_segcount + extra) want *= 2;
    ns = (glc_seg *)glc_realloc(g_segs, (size_t)want * sizeof(glc_seg));
    if (!ns) return 0;
    g_segs = ns;
    g_segcap = want;
  }
  return 1;
}

/* Append one vertex to the segment for `mode`, merging with the previous
 * segment when it continues the same primitive class. */
static void seg_push(int mode, const glc_vertex *v) {
  if (!vbuf_reserve(1)) return;
  if (!seg_reserve(1)) return;
  if (g_segcount == 0 || g_segs[g_segcount - 1].mode != mode ||
      g_segs[g_segcount - 1].start + g_segs[g_segcount - 1].count != g_vcount) {
    g_segs[g_segcount].start = g_vcount;
    g_segs[g_segcount].count = 0;
    g_segs[g_segcount].mode = mode;
    g_segcount++;
  }
  g_vbuf[g_vcount++] = *v;
  g_segs[g_segcount - 1].count++;
}

/* Emit `v` as a point/line/triangle depending on the primitive class. */
static void emit_point(const glc_vertex *v) { seg_push(GL_POINTS, v); }

static void emit_line(const glc_vertex *a, const glc_vertex *b) {
  seg_push(GL_LINES, a);
  seg_push(GL_LINES, b);
}

/* Triangles honour glPolygonMode: when either face is GL_LINE the triangle is
 * rasterised as its three edges instead (the GL fixed-function meaning). */
static void emit_triangle(const glc_vertex *a, const glc_vertex *b,
                          const glc_vertex *c) {
  int line_mode = (glc_st.a.poly_front_mode == GL_LINE ||
                   glc_st.a.poly_back_mode == GL_LINE);
  if (line_mode) {
    emit_line(a, b);
    emit_line(b, c);
    emit_line(c, a);
    return;
  }
  seg_push(GL_TRIANGLES, a);
  seg_push(GL_TRIANGLES, b);
  seg_push(GL_TRIANGLES, c);
}

unsigned glc_imm_begin_total, glc_imm_end_total, glc_imm_vertices;
unsigned glc_imm_mode_quads, glc_imm_mode_tris;
void glc_begin(uint32_t mode) {
  glc_imm_begin_total++;
  if (mode == 0x0007) glc_imm_mode_quads++;
  else if (mode == 0x0004) glc_imm_mode_tris++;
  if (g_in_begin) {
    glc_warn_once(&g_warn_begin_nest, "glBegin inside glBegin ignored");
    return;
  }
  switch (mode) {
    case GL_POINTS: case GL_LINES: case GL_LINE_STRIP: case GL_LINE_LOOP:
    case GL_TRIANGLES: case GL_TRIANGLE_STRIP: case GL_TRIANGLE_FAN:
    case GL_QUADS: case GL_QUAD_STRIP: case GL_POLYGON:
      break;
    default:
      glc_warn_once(&g_warn_bad_mode, "glBegin(0x%X) ignored", mode);
      return;
  }
  GLC_LIST_ONLY(GLL_BEGIN, (int)mode, 0, 0, NULL, 0);
  g_begin_mode = mode;
  g_in_begin = 1;
  g_prim_n = 0;
}

/* Called for each vertex that completes (or advances) the current primitive. */
static void primitive_vertex(const glc_vertex *v) {
  glc_vertex cv = *v;
  switch (g_begin_mode) {
    case GL_POINTS:
      emit_point(&cv);
      break;
    case GL_LINES:
      if ((g_prim_n & 1) == 0) {
        g_ring[0] = cv;
      } else {
        emit_line(&g_ring[0], &cv);
      }
      g_prim_n++;
      break;
    case GL_LINE_STRIP:
      if (g_prim_n >= 1) emit_line(&g_ring[0], &cv);
      g_ring[0] = cv;
      g_prim_n++;
      break;
    case GL_LINE_LOOP:
      if (g_prim_n >= 1) emit_line(&g_ring[0], &cv);
      if (g_prim_n == 0) g_ring[1] = cv;      /* remember the first vertex */
      g_ring[0] = cv;
      g_prim_n++;
      break;
    case GL_TRIANGLES:
      if (g_prim_n % 3 == 0) g_ring[0] = cv;
      else if (g_prim_n % 3 == 1) g_ring[1] = cv;
      else emit_triangle(&g_ring[0], &g_ring[1], &cv);
      g_prim_n++;
      break;
    case GL_TRIANGLE_STRIP:
      if (g_prim_n >= 2) {
        if (g_prim_n & 1)
          emit_triangle(&g_ring[1], &g_ring[0], &cv);
        else
          emit_triangle(&g_ring[0], &g_ring[1], &cv);
      }
      g_ring[1] = g_ring[0];
      g_ring[0] = cv;
      g_prim_n++;
      break;
    case GL_TRIANGLE_FAN:
      if (g_prim_n == 0) g_ring[1] = cv;      /* centre */
      else if (g_prim_n >= 2) emit_triangle(&g_ring[1], &g_ring[0], &cv);
      g_ring[0] = cv;
      g_prim_n++;
      break;
    case GL_QUADS:
      if (g_prim_n % 4 == 0) g_ring[0] = cv;
      else if (g_prim_n % 4 == 1) g_ring[1] = cv;
      else if (g_prim_n % 4 == 2) g_ring[2] = cv;
      else {
        /* v0 v1 v2 v3 -> (v0 v1 v2) (v0 v2 v3): winding preserved */
        emit_triangle(&g_ring[0], &g_ring[1], &g_ring[2]);
        emit_triangle(&g_ring[0], &g_ring[2], &cv);
      }
      g_prim_n++;
      break;
    case GL_QUAD_STRIP:
      /* vertices arrive in pairs: the quad i is (v2i, v2i+1, v2i+3, v2i+2).
       * Keep a=v2i and b=v2i+1, then the two trianges are (a,b,d) and (a,d,c)
       * with c=v2i+2, d=v2i+3. */
      if (g_prim_n == 0) g_ring[0] = cv;              /* a */
      else if (g_prim_n == 1) g_ring[1] = cv;         /* b */
      else if ((g_prim_n & 1) == 0) g_ring[2] = cv;   /* c */
      else {
        emit_triangle(&g_ring[0], &g_ring[1], &cv);   /* (a,b,d) */
        emit_triangle(&g_ring[0], &cv, &g_ring[2]);   /* (a,d,c) */
        g_ring[0] = g_ring[2];                        /* a <- c */
        g_ring[1] = cv;                               /* b <- d */
      }
      g_prim_n++;
      break;
    case GL_POLYGON:
      if (g_prim_n == 0) g_ring[1] = cv;      /* first vertex (fan apex) */
      else if (g_prim_n >= 2) emit_triangle(&g_ring[1], &g_ring[0], &cv);
      g_ring[0] = cv;
      g_prim_n++;
      break;
    default:
      break;
  }
}

void glc_end(void) {
  glc_imm_end_total++;
  if (!g_in_begin) {
    static int warn;
    glc_warn_once(&warn, "glEnd without glBegin ignored");
    return;
  }
  GLC_LIST_ONLY(GLL_END, 0, 0, 0, NULL, 0);
  if ((g_begin_mode == GL_LINE_LOOP) && g_prim_n >= 2)
    emit_line(&g_ring[0], &g_ring[1]);        /* close the loop */
  g_in_begin = 0;
  g_prim_n = 0;
  /* NOTE: no flush here on purpose.  Consecutive Begin/End pairs that share
   * state accumulate into one batch; the flush happens on the next state
   * change, discrete draw, clear or frame boundary. */
}

/* ---- attribute setters ---- */
#define GLC_RECORDV(op, f, nf)                                                 \
  do {                                                                         \
    if (glc_st.list_mode) {                                                     \
      glc_list_record((op), 0, 0, 0, (f), (nf));                               \
      if (glc_st.list_mode == 1) return;                                        \
    }                                                                          \
  } while (0)

void glc_vertex2f(float x, float y) {
  float f[2] = {x, y};
  GLC_RECORDV(GLL_VERTEX2F, f, 2);
  g_cur.px = x;
  g_cur.py = y;
  g_cur.pz = 0.0f;
  if (!g_in_begin) {
    glc_warn_once(&g_warn_vertex_no_begin, "glVertex outside glBegin ignored");
    return;
  }
  primitive_vertex(&g_cur);
}

void glc_vertex3f(float x, float y, float z) {
  float f[3] = {x, y, z};
  GLC_RECORDV(GLL_VERTEX3F, f, 3);
  g_cur.px = x;
  g_cur.py = y;
  g_cur.pz = z;
  if (!g_in_begin) {
    glc_warn_once(&g_warn_vertex_no_begin, "glVertex outside glBegin ignored");
    return;
  }
  primitive_vertex(&g_cur);
}

void glc_vertex4f(float x, float y, float z, float w) {
  float f[4] = {x, y, z, w};
  GLC_RECORDV(GLL_VERTEX4F, f, 4);
  g_cur.px = x;
  g_cur.py = y;
  g_cur.pz = z;
  if (!g_in_begin) {
    glc_warn_once(&g_warn_vertex_no_begin, "glVertex outside glBegin ignored");
    return;
  }
  primitive_vertex(&g_cur);
}

void glc_vertex3fv(const float *v) {
  if (!v) return;
  glc_vertex3f(v[0], v[1], v[2]);
}

void glc_normal3f(float x, float y, float z) {
  float f[3] = {x, y, z};
  GLC_RECORDV(GLL_NORMAL3F, f, 3);
  g_cur.nx = x;
  g_cur.ny = y;
  g_cur.nz = z;
  glc_st.cur_normal[0] = x;
  glc_st.cur_normal[1] = y;
  glc_st.cur_normal[2] = z;
}

void glc_normal3fv(const float *v) {
  if (!v) return;
  glc_normal3f(v[0], v[1], v[2]);
}

void glc_color3f(float r, float g, float b) { glc_color4f(r, g, b, 1.0f); }

void glc_color3fv(const float *v) {
  if (!v) return;
  glc_color4f(v[0], v[1], v[2], 1.0f);
}

void glc_color4fv(const float *v) {
  if (!v) return;
  glc_color4f(v[0], v[1], v[2], v[3]);
}

void glc_color4f(float r, float g, float b, float a) {
  float f[4] = {r, g, b, a};
  GLC_RECORDV(GLL_COLOR4F, f, 4);
  glc_st.cur_color[0] = r;
  glc_st.cur_color[1] = g;
  glc_st.cur_color[2] = b;
  glc_st.cur_color[3] = a;
  g_cur.r = r;
  g_cur.g = g;
  g_cur.b = b;
  g_cur.a = a;
  glc_shader_mark_dirty(1u << 8);   /* colour material / primary colour */
}

void glc_color4ub(uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
  glc_color4f((float)r / 255.0f, (float)g / 255.0f, (float)b / 255.0f,
              (float)a / 255.0f);
}

void glc_color3ub(uint8_t r, uint8_t g, uint8_t b) {
  glc_color4ub(r, g, b, 255);
}

void glc_tex_coord1f(float s) { glc_tex_coord2f(s, 0.0f); }

void glc_tex_coord2f(float s, float t) {
  float f[2] = {s, t};
  int u = glc_st.active_unit;
  GLC_RECORDV(GLL_TEXCOORD2F, f, 2);
  if (u >= GLC_MAX_TEXTURE_UNITS) u = 0;
  glc_st.cur_tex[u][0] = s;
  glc_st.cur_tex[u][1] = t;
  glc_st.cur_tex[u][2] = 0.0f;
  glc_st.cur_tex[u][3] = 1.0f;
  g_cur.u0 = s;
  g_cur.v0 = t;
}

void glc_tex_coord2fv(const float *v) {
  if (!v) return;
  glc_tex_coord2f(v[0], v[1]);
}

void glc_tex_coord3fv(const float *v) {
  if (!v) return;
  float f[3];
  f[0] = v[0];
  f[1] = v[1];
  f[2] = v[2];
  GLC_RECORDV(GLL_TEXCOORD3FV, f, 3);
  glc_tex_coord2f(f[0], f[1]);
}

void glc_tex_coord4fv(const float *v) {
  if (!v) return;
  float f[4];
  f[0] = v[0];
  f[1] = v[1];
  f[2] = v[2];
  f[3] = v[3];
  GLC_RECORDV(GLL_TEXCOORD4FV, f, 4);
  /* q is ignored by the emulation shader unless it is not 1 */
  if (v[3] != 0.0f && v[3] != 1.0f) glc_tex_coord2f(v[0] / v[3], v[1] / v[3]);
  else glc_tex_coord2f(v[0], v[1]);
}

void glc_multi_tex_coord2f(uint32_t unit, float s, float t) {
  int save = glc_st.active_unit;
  if (unit >= GLC_MAX_TEXTURE_UNITS) {
    static int warn;
    glc_warn_once(&warn, "glMultiTexCoord(unit %u) beyond %d ignored", unit,
                  GLC_MAX_TEXTURE_UNITS);
    return;
  }
  glc_st.active_unit = (int)unit;
  glc_tex_coord2f(s, t);
  glc_st.active_unit = save;
}

void glc_multi_tex_coord4fv(uint32_t unit, const float *v) {
  if (!v) return;
  glc_multi_tex_coord2f(unit, v[0], v[1]);
}

/* ====================================================================== */
/* Flushing                                                               */
/* ====================================================================== */
static uint32_t g_vbo, g_vbo_cap;

/* Test hook: a copy of the vertices of the most recent flush, so the unit test
 * can verify triangulation/winding without a GPU. */
static glc_vertex g_last_batch[64];
static int g_last_batch_n;

const glc_vertex *glc_test_last_batch(int *count) {
  if (count) *count = g_last_batch_n;
  return g_last_batch_n ? g_last_batch : NULL;
}

static int g_attribs_setup;

/* A new GL context invalidates the batch VBO and the vertex-array binding. */
void glc_immediate_forget_gl_objects(void) {
  g_vbo = 0;
  g_vbo_cap = 0;
  g_attribs_setup = 0;
  g_vcount = 0;
  g_segcount = 0;
  g_last_batch_n = 0;
}
static uint32_t g_stats_frames_at_flush;

void glc_flush_batch(void) {
  const glc_backend *d;
  int i;
  int total = g_vcount;

  if (g_segcount == 0 || total == 0) {
    g_vcount = 0;
    g_segcount = 0;
    return;
  }
  d = glc_dev();
  glc_stat_batch();
  g_last_batch_n = total < 64 ? total : 64;
  memcpy(g_last_batch, g_vbuf, (size_t)g_last_batch_n * sizeof(glc_vertex));
  if (!d) {
    /* headless: the draw is dropped but the geometry was still validated, so a
     * headless run exercises exactly the same code paths. */
    g_vcount = 0;
    g_segcount = 0;
    return;
  }
  if (g_in_begin) {
    /* a flush in the middle of a primitive would tear it apart: finish it */
    g_in_begin = 0;
  }

  glc_apply_state();
  glc_shader_use();
  glc_shader_upload_uniforms();
  glc_shader_bind_textures();

  if (!g_vbo && d->gen_buffers) d->gen_buffers(1, &g_vbo);
  if (d->bind_buffer) d->bind_buffer(GL_ARRAY_BUFFER, g_vbo);
  if (d->buffer_data) {
    if ((uint32_t)total > g_vbo_cap) {
      size_t bytes = (size_t)total * sizeof(glc_vertex);
      d->buffer_data(GL_ARRAY_BUFFER, bytes, g_vbuf, GL_STREAM_DRAW);
      g_vbo_cap = (uint32_t)total;
    } else {
      /* orphan + subdata keeps the driver from stalling on the old contents */
      size_t bytes = (size_t)g_vbo_cap * sizeof(glc_vertex);
      d->buffer_data(GL_ARRAY_BUFFER, bytes, NULL, GL_STREAM_DRAW);
      if (d->buffer_sub_data)
        d->buffer_sub_data(GL_ARRAY_BUFFER, 0,
                           (size_t)total * sizeof(glc_vertex), g_vbuf);
      else
        d->buffer_data(GL_ARRAY_BUFFER, (size_t)total * sizeof(glc_vertex),
                       g_vbuf, GL_STREAM_DRAW);
    }
  }
  if (d->vertex_attrib_pointer) {
    const int stride = (int)sizeof(glc_vertex);
    d->vertex_attrib_pointer(GLC_ATTR_POS, 3, GL_FLOAT, 0, stride,
                             (const void *)(size_t)0);
    d->vertex_attrib_pointer(GLC_ATTR_NORMAL, 3, GL_FLOAT, 0, stride,
                             (const void *)(size_t)12);
    d->vertex_attrib_pointer(GLC_ATTR_UV0, 2, GL_FLOAT, 0, stride,
                             (const void *)(size_t)24);
    d->vertex_attrib_pointer(GLC_ATTR_UV1, 2, GL_FLOAT, 0, stride,
                             (const void *)(size_t)32);
    d->vertex_attrib_pointer(GLC_ATTR_COLOR, 4, GL_FLOAT, 0, stride,
                             (const void *)(size_t)40);
    d->vertex_attrib_pointer(GLC_ATTR_FOG, 1, GL_FLOAT, 0, stride,
                             (const void *)(size_t)56);
    if (!g_attribs_setup) {
      int a;
      for (a = 0; a < GLC_ATTR_COUNT; a++)
        if (d->enable_attrib_array) d->enable_attrib_array((unsigned)a);
      g_attribs_setup = 1;
    }
  }
  for (i = 0; i < g_segcount; i++) {
    if (g_segs[i].count <= 0) continue;
    if (d->draw_arrays) d->draw_arrays((unsigned)g_segs[i].mode, g_segs[i].start,
                                       g_segs[i].count);
    glc_stat_draw(g_segs[i].count);
  }
  (void)g_stats_frames_at_flush;
  g_vcount = 0;
  g_segcount = 0;
}

/* ====================================================================== */
/* Client vertex arrays                                                   */
/* ====================================================================== */
static int type_size(uint32_t type) {
  switch (type) {
    case GL_UNSIGNED_BYTE: case GL_BYTE: return 1;
    case GL_SHORT: case GL_UNSIGNED_SHORT: return 2;
    case GL_INT: case GL_UNSIGNED_INT: case GL_FLOAT: return 4;
    case GL_DOUBLE: return 8;
    default: return 0;
  }
}

void glc_client_state(uint32_t cap, int on) {
  int idx = -1;
  switch (cap) {
    case GL_VERTEX_ARRAY: idx = GLC_ATTR_POS; break;
    case GL_NORMAL_ARRAY: idx = GLC_ATTR_NORMAL; break;
    case GL_COLOR_ARRAY: idx = GLC_ATTR_COLOR; break;
    case GL_TEXTURE_COORD_ARRAY: idx = GLC_ATTR_UV0; break;
    default:
      glc_warn_once(&g_warn_bad_mode, "gl%sClientState(0x%X) unsupported",
                    on ? "Enable" : "Disable", cap);
      return;
  }
  if (glc_st.client[idx].enabled != on) {
    glc_st.client[idx].enabled = on;
    glc_flush_batch();
  }
}

static void set_client(glc_client_array *a, int size, uint32_t type, int stride,
                       uint32_t addr, const char *what) {
  if (!type_size(type)) {
    glc_warn_once(&g_warn_bad_mode, "%s: bad type 0x%X", what, type);
    return;
  }
  a->size = size;
  a->type = (int)type;
  a->stride = stride;
  a->addr = addr;
}

void glc_vertex_pointer(int size, uint32_t type, int stride, uint32_t addr) {
  if (size < 2 || size > 4) {
    glc_warn_once(&g_warn_bad_mode, "glVertexPointer(size=%d) ignored", size);
    return;
  }
  set_client(&glc_st.client[GLC_ATTR_POS], size, type, stride, addr,
             "glVertexPointer");
}

void glc_normal_pointer(uint32_t type, int stride, uint32_t addr) {
  set_client(&glc_st.client[GLC_ATTR_NORMAL], 3, type, stride, addr,
             "glNormalPointer");
}

void glc_color_pointer(int size, uint32_t type, int stride, uint32_t addr) {
  if (size != 3 && size != 4) {
    glc_warn_once(&g_warn_bad_mode, "glColorPointer(size=%d) ignored", size);
    return;
  }
  set_client(&glc_st.client[GLC_ATTR_COLOR], size, type, stride, addr,
             "glColorPointer");
}

void glc_tex_coord_pointer(int size, uint32_t type, int stride, uint32_t addr) {
  if (size < 1 || size > 4) {
    glc_warn_once(&g_warn_bad_mode, "glTexCoordPointer(size=%d) ignored", size);
    return;
  }
  set_client(&glc_st.client[GLC_ATTR_UV0], size, type, stride, addr,
             "glTexCoordPointer");
}

/* Read `n` components of a client array element into out[0..3]. */
static int read_client(const glc_client_array *a, int index, float *out) {
  int elemsz = type_size(a->type);
  uint32_t stride = a->stride ? (uint32_t)a->stride : (uint32_t)(elemsz * a->size);
  uint32_t addr = a->addr + stride * (uint32_t)index;
  const uint8_t *p;
  int i;
  if (!elemsz) return 0;
  p = glc_guest_ptr(addr, (uint32_t)elemsz * (uint32_t)a->size);
  if (!p) return 0;
  for (i = 0; i < 4; i++) out[i] = (i == 3) ? 1.0f : 0.0f;
  switch (a->type) {
    case GL_FLOAT:
      for (i = 0; i < a->size; i++) out[i] = ((const float *)(const void *)p)[i];
      break;
    case GL_DOUBLE:
      for (i = 0; i < a->size; i++) out[i] = (float)((const double *)(const void *)p)[i];
      break;
    case GL_SHORT: {
      const int16_t *s = (const int16_t *)(const void *)p;
      float sc = (a->size == 4) ? (1.0f / 32767.0f) : 1.0f;
      for (i = 0; i < a->size; i++) out[i] = (float)s[i] * sc;
      break;
    }
    case GL_UNSIGNED_SHORT: {
      const uint16_t *s = (const uint16_t *)(const void *)p;
      for (i = 0; i < a->size; i++) out[i] = (float)s[i];
      break;
    }
    case GL_INT: {
      const int32_t *s = (const int32_t *)(const void *)p;
      for (i = 0; i < a->size; i++) out[i] = (float)s[i];
      break;
    }
    case GL_UNSIGNED_INT: {
      const uint32_t *s = (const uint32_t *)(const void *)p;
      for (i = 0; i < a->size; i++) out[i] = (float)s[i];
      break;
    }
    case GL_UNSIGNED_BYTE: {
      const uint8_t *s = p;
      /* colours are normalised, positions are not (GL rule) */
      float sc = (a == &glc_st.client[GLC_ATTR_COLOR]) ? (1.0f / 255.0f) : 1.0f;
      for (i = 0; i < a->size; i++) out[i] = (float)s[i] * sc;
      break;
    }
    case GL_BYTE: {
      const int8_t *s = (const int8_t *)(const void *)p;
      for (i = 0; i < a->size; i++) out[i] = (float)s[i];
      break;
    }
    default:
      return 0;
  }
  return 1;
}

static void build_client_vertex(glc_vertex *v, int index) {
  float t[4];
  int i;
  v->px = v->py = v->pz = 0.0f;
  v->nx = 0.0f;
  v->ny = 0.0f;
  v->nz = 1.0f;
  v->u0 = v->v0 = v->u1 = v->v1 = 0.0f;
  v->r = v->g = v->b = v->a = 1.0f;
  v->fog = 0.0f;
  if (glc_st.client[GLC_ATTR_POS].enabled &&
      read_client(&glc_st.client[GLC_ATTR_POS], index, t)) {
    v->px = t[0];
    v->py = t[1];
    v->pz = (glc_st.client[GLC_ATTR_POS].size >= 3) ? t[2] : 0.0f;
  }
  if (glc_st.client[GLC_ATTR_NORMAL].enabled &&
      read_client(&glc_st.client[GLC_ATTR_NORMAL], index, t)) {
    v->nx = t[0];
    v->ny = t[1];
    v->nz = t[2];
  }
  if (glc_st.client[GLC_ATTR_COLOR].enabled &&
      read_client(&glc_st.client[GLC_ATTR_COLOR], index, t)) {
    v->r = t[0];
    v->g = t[1];
    v->b = t[2];
    v->a = (glc_st.client[GLC_ATTR_COLOR].size == 4) ? t[3] : 1.0f;
  } else {
    for (i = 0; i < 4; i++) t[i] = glc_st.cur_color[i];
    v->r = t[0]; v->g = t[1]; v->b = t[2]; v->a = t[3];
  }
  if (glc_st.client[GLC_ATTR_UV0].enabled &&
      read_client(&glc_st.client[GLC_ATTR_UV0], index, t)) {
    v->u0 = t[0];
    v->v0 = t[1];
  }
}

/* ---- invert-agent (task-19): world lighting probe ------------------------
 * Host: SREC_WL_TRACE=1.  Android: temporary diagnostic build (bounded).
 * For the first few lit client-array draws, print the effective state and
 * three sample vertices (position/normal/colour/uv) so the lit colour can be
 * recomputed from the light/material trace. */
#if defined(_WIN32) || defined(__ANDROID__)
#if defined(_WIN32) && !defined(__ANDROID__)
extern unsigned long __stdcall GetEnvironmentVariableA(const char *, char *,
                                                       unsigned long);
#endif
static int wl_dr_on(void) {
#if defined(_WIN32) && !defined(__ANDROID__)
  static int s = -1;
  if (s < 0) {
    char b[8];
    s = (GetEnvironmentVariableA("SREC_WL_TRACE", b, sizeof b) && b[0] == '1')
            ? 1 : 0;
  }
  return s;
#else
  return 1;
#endif
}
typedef struct {
  int lighting, mask, arr, col0, col1, col2, col3;
  int texmode, blend, bsrc, bdst, atest, afunc, aref;
  int fog, fogmode, cull, colmat, ma0, ma1, ma2, md0, md1, md2, mda, me0,
      me1, me2;
  /* sample data (not part of the combination key) */
  int texid, p0, p1, p2, n0, n1, n2, x0, x1;
  unsigned n;
} wl_combo;
static wl_combo wl_tab[64];
static int wl_nt, wl_world;
static unsigned wl_total, wl_ovf;
static int wl_qi(float v) {
  return (int)(v * 1000.0f + (v < 0.0f ? -0.5f : 0.5f));
}
static int wl_qb(float v) { /* colour/material bucket 0..5 */
  int x = (int)(v * 5.0f + 0.5f);
  return x < 0 ? 0 : (x > 5 ? 5 : x);
}
/* Device debug switches (marker files in the app files dir):
 *   srec_wl_skiplm    - skip the multiply-blend pass (GL_DST_COLOR/GL_ZERO),
 *                       the second "lightmap" pass of RndrGL
 *   srec_wl_skipalpha - skip unlit alpha-blended draws */
static int wl_skip_lm, wl_skip_alpha;
#if defined(__ANDROID__)
extern int access(const char *, int);
static int wl_flag_file(const char *name) {
  static const char pre[] = "/data/user/0/org.enclave.port/files/";
  char p[128];
  int k = 0;
  while (pre[k]) { p[k] = pre[k]; k++; }
  while (*name && k < 126) p[k++] = *name++;
  p[k] = 0;
  return access(p, 0) == 0;
}
#endif
static int wl_should_skip(void) {
#if defined(__ANDROID__)
  if (wl_skip_lm && glc_cap_on(GL_BLEND) &&
      glc_st.a.blend_src == GL_DST_COLOR && glc_st.a.blend_dst == GL_ZERO)
    return 1;
  if (wl_skip_alpha && !glc_cap_on(GL_LIGHTING) && glc_cap_on(GL_BLEND))
    return 1;
#endif
  return 0;
}
static void wl_draw_probe(uint32_t mode, int count, const uint8_t *idxp,
                          int idx_type) {
  unsigned arrm, mask = 0u;
  int k, idx, lighting, blend, atest, fog;
  uint32_t i0 = 0;
  glc_vertex v0;
  wl_combo c;
  (void)mode;
  if (!wl_dr_on()) return;
#if defined(__ANDROID__)
  {
    static unsigned wl_ck;
    if ((wl_ck++ & 127u) == 0u) {
      wl_skip_lm = wl_flag_file("srec_wl_skiplm");
      wl_skip_alpha = wl_flag_file("srec_wl_skipalpha");
    }
  }
#endif
  if (!glc_st.client[GLC_ATTR_POS].enabled) return;
  for (k = 0; k < GLC_MAX_LIGHTS; k++)
    if (glc_st.a.light[k].enabled) mask |= 1u << k;
  lighting = glc_cap_on(GL_LIGHTING) ? 1 : 0;
  blend = glc_cap_on(GL_BLEND) ? 1 : 0;
  atest = glc_cap_on(GL_ALPHA_TEST) ? 1 : 0;
  fog = glc_cap_on(GL_FOG) ? 1 : 0;
  /* The world starts with the first lit draw that has GL_LIGHT0+1 on. */
  if (!wl_world) {
    if (lighting && mask == 0x3u) {
      wl_world = 1;
      glc_logf("wl-dsum-world-start");
    } else {
      return;
    }
  }
  arrm = 1u;
  if (glc_st.client[GLC_ATTR_NORMAL].enabled) arrm |= 2u;
  if (glc_st.client[GLC_ATTR_COLOR].enabled) arrm |= 4u;
  if (glc_st.client[GLC_ATTR_UV0].enabled) arrm |= 8u;
  if (idxp && count > 0) {
    i0 = (idx_type == GL_UNSIGNED_SHORT)
             ? (uint32_t)((const uint16_t *)(const void *)idxp)[0]
             : (idx_type == GL_UNSIGNED_INT)
                   ? ((const uint32_t *)(const void *)idxp)[0]
                   : (uint32_t)idxp[0];
  }
  build_client_vertex(&v0, (int)i0);
  memset(&c, 0, sizeof c);
  c.lighting = lighting; c.mask = (int)mask; c.arr = (int)arrm;
  c.col0 = wl_qb(v0.r); c.col1 = wl_qb(v0.g);
  c.col2 = wl_qb(v0.b); c.col3 = wl_qb(v0.a);
  c.texmode = (int)glc_st.a.texenv[0].mode;
  c.blend = blend;
  c.bsrc = (int)glc_st.a.blend_src; c.bdst = (int)glc_st.a.blend_dst;
  c.atest = atest;
  c.afunc = (int)glc_st.a.alpha_func; c.aref = wl_qi(glc_st.a.alpha_ref);
  c.fog = fog; c.fogmode = (int)glc_st.a.fog_mode;
  c.cull = (int)glc_st.a.cull_mode;
  c.colmat = glc_st.a.color_material ? 1 : 0;
  c.ma0 = wl_qb(glc_st.a.material.ambient[0]);
  c.ma1 = wl_qb(glc_st.a.material.ambient[1]);
  c.ma2 = wl_qb(glc_st.a.material.ambient[2]);
  c.md0 = wl_qb(glc_st.a.material.diffuse[0]);
  c.md1 = wl_qb(glc_st.a.material.diffuse[1]);
  c.md2 = wl_qb(glc_st.a.material.diffuse[2]);
  c.mda = wl_qb(glc_st.a.material.diffuse[3]);
  c.me0 = wl_qb(glc_st.a.material.emission[0]);
  c.me1 = wl_qb(glc_st.a.material.emission[1]);
  c.me2 = wl_qb(glc_st.a.material.emission[2]);
  c.texid = (int)glc_st.a.bound_tex[0];
  c.p0 = wl_qi(v0.px); c.p1 = wl_qi(v0.py); c.p2 = wl_qi(v0.pz);
  c.n0 = wl_qi(v0.nx); c.n1 = wl_qi(v0.ny); c.n2 = wl_qi(v0.nz);
  c.x0 = wl_qi(v0.u0); c.x1 = wl_qi(v0.v0);
  for (idx = 0; idx < wl_nt; idx++)
    if (memcmp(&wl_tab[idx], &c, offsetof(wl_combo, texid)) == 0) break;
  if (idx < wl_nt) {
    wl_tab[idx].n++;
  } else if (wl_nt < 64) {
    c.n = 1;
    wl_tab[wl_nt] = c;
    glc_logf("wl-dsum #%d light=%d mask=0x%X arr=%x col=%d,%d,%d,%d "
             "tex=0x%X blend=%d,%d,%d at=%d,0x%X,%d fog=%d,%d cull=0x%X cm=%d",
             wl_nt, c.lighting, c.mask, c.arr, c.col0, c.col1, c.col2, c.col3,
             c.texmode, c.blend, c.bsrc, c.bdst, c.atest, c.afunc, c.aref,
             c.fog, c.fogmode, c.cull, c.colmat);
    glc_logf("wl-dsum2 #%d bind=%d mA=%d,%d,%d mD=%d,%d,%d,%d em=%d,%d,%d "
             "pos=%d,%d,%d nrm=%d,%d,%d uv=%d,%d", wl_nt, c.texid, c.ma0,
             c.ma1, c.ma2, c.md0, c.md1, c.md2, c.mda, c.me0, c.me1, c.me2,
             c.p0, c.p1, c.p2, c.n0, c.n1, c.n2, c.x0, c.x1);
    wl_nt++;
  } else {
    wl_ovf++;
  }
  wl_total++;
  if (wl_total % 1000u == 0u) {
    for (idx = 0; idx < wl_nt; idx++)
      glc_logf("wl-dsum-stat #%d n=%u total=%u ovf=%u", idx, wl_tab[idx].n,
               wl_total, wl_ovf);
  }
}
#else
#define wl_draw_probe(m, c, p, t) ((void)0)
#define wl_should_skip() 0
#endif

/* ---- perf-agent (task-14): fast client-array path -------------------------
 * Sampling (chain build) put the GL layer at ~11% of the world frame:
 * read_client 4.7%, build_client_vertex 2.3%, primitive_vertex 1.3%,
 * seg_push 0.9%.  Every vertex ran 3-4 generic read_client() calls (type
 * switch, guest range check, component loop) and then copied a 60-byte
 * glc_vertex through three seg_push() calls.  This path handles the common
 * fixed-function case directly:
 *   mode GL_TRIANGLES or GL_QUADS (not polygon line mode),
 *   POS float(2..4) required; NORMAL float(3); COLOR float(3/4) or
 *   ubyte(3/4); UV0 float(1..4) -- each attribute validated ONCE per draw
 *   (max index + element size inside the guest window), then vertices are
 *   written straight into g_vbuf in one reserved segment.
 * Anything else returns 0 and the generic path below runs unchanged. */
typedef struct {
  const uint8_t *base;
  uint32_t stride;
  int size;
  int ok;
} glc_fast_attr;

#define GLC_FAST_POS 0
#define GLC_FAST_NOR 1
#define GLC_FAST_UV  2
#define GLC_FAST_COL 3
#define GLC_FAST_COUNT 4

static int glc_attr_prep(glc_fast_attr *fa, const glc_client_array *a,
                         uint64_t max_idx, int type, int size_lo, int size_hi) {
  uint32_t elemsz, need, stride;
  uint64_t span;
  const uint8_t *base;
  fa->ok = 0;
  if (!a->enabled) return 1;
  if (a->type != type || a->size < size_lo || a->size > size_hi) return 0;
  elemsz = (uint32_t)type_size(a->type);
  if (!elemsz) return 0;
  need = elemsz * (uint32_t)a->size;
  stride = a->stride ? (uint32_t)a->stride : need;
  if (!stride) return 0;
  span = (uint64_t)stride * max_idx + need;
  if ((uint64_t)a->addr + span > 0xFFFFFFFFull) return 0;
  base = glc_guest_ptr(a->addr, (uint32_t)span);
  if (!base) return 0;
  fa->base = base;
  fa->stride = stride;
  fa->size = a->size;
  fa->ok = 1;
  return 1;
}

static inline uint32_t glc_idx_at(const uint8_t *p, int type, int i) {
  if (type == GL_UNSIGNED_SHORT) return ((const uint16_t *)(const void *)p)[i];
  if (type == GL_UNSIGNED_INT) return ((const uint32_t *)(const void *)p)[i];
  return p[i];
}

static inline void glc_fill_vertex(glc_vertex *v, uint32_t idx,
                                   const glc_fast_attr *fa, const float *cc) {
  const glc_fast_attr *a = &fa[GLC_FAST_POS];
  const float *p = (const float *)(const void *)(a->base + a->stride * idx);
  v->px = p[0];
  v->py = p[1];
  v->pz = (a->size >= 3) ? p[2] : 0.0f;
  if (fa[GLC_FAST_NOR].ok) {
    const float *n = (const float *)(const void *)
        (fa[GLC_FAST_NOR].base + fa[GLC_FAST_NOR].stride * idx);
    v->nx = n[0];
    v->ny = n[1];
    v->nz = n[2];
  } else {
    v->nx = 0.0f;
    v->ny = 0.0f;
    v->nz = 1.0f;
  }
  v->u1 = v->v1 = 0.0f;
  if (fa[GLC_FAST_UV].ok) {
    const float *t = (const float *)(const void *)
        (fa[GLC_FAST_UV].base + fa[GLC_FAST_UV].stride * idx);
    v->u0 = t[0];
    v->v0 = (fa[GLC_FAST_UV].size >= 2) ? t[1] : 0.0f;
  } else {
    v->u0 = 0.0f;
    v->v0 = 0.0f;
  }
  if (fa[GLC_FAST_COL].ok) {
    const glc_fast_attr *ca = &fa[GLC_FAST_COL];
    if (glc_st.client[GLC_ATTR_COLOR].type == GL_FLOAT) {
      const float *c = (const float *)(const void *)(ca->base + ca->stride * idx);
      v->r = c[0];
      v->g = c[1];
      v->b = c[2];
      v->a = (ca->size == 4) ? c[3] : 1.0f;
    } else {
      const uint8_t *c = ca->base + ca->stride * idx;
      v->r = (float)c[0] * (1.0f / 255.0f);
      v->g = (float)c[1] * (1.0f / 255.0f);
      v->b = (float)c[2] * (1.0f / 255.0f);
      v->a = (ca->size == 4) ? (float)c[3] * (1.0f / 255.0f) : 1.0f;
    }
  } else {
    v->r = cc[0];
    v->g = cc[1];
    v->b = cc[2];
    v->a = cc[3];
  }
  v->fog = 0.0f;
}

/* Returns 1 when the draw was handled (including the trivial no-output case),
 * 0 to fall back to the generic stream path. */
/* perf-agent (task-14): on by default; SREC_GL_FAST=0 (host) or marker
 * files/srec_no_gl_fast (device) falls back to the generic stream path. */
int srec_gl_fast = 1;

static int draw_stream_fast(uint32_t mode, int count, const uint8_t *idxp,
                            int idx_type, int first_idx) {
  glc_client_array *pos = &glc_st.client[GLC_ATTR_POS];
  glc_client_array *nor = &glc_st.client[GLC_ATTR_NORMAL];
  glc_client_array *col = &glc_st.client[GLC_ATTR_COLOR];
  glc_client_array *uv = &glc_st.client[GLC_ATTR_UV0];
  glc_fast_attr fa[GLC_FAST_COUNT];
  uint64_t max_idx = 0;
  int ntri, nout, i, indexed = idxp != NULL;
  glc_seg *seg;
  const float *cc = glc_st.cur_color;

  if (!srec_gl_fast) return 0;
  if (mode != GL_TRIANGLES && mode != GL_QUADS) return 0;
  if (glc_st.a.poly_front_mode == GL_LINE ||
      glc_st.a.poly_back_mode == GL_LINE) return 0;
  if (!pos->enabled || count <= 0) return 0;
  if (indexed) {
    for (i = 0; i < count; i++) {
      uint32_t v = glc_idx_at(idxp, idx_type, i);
      if ((uint64_t)v > max_idx) max_idx = v;
    }
  } else {
    if (first_idx < 0) return 0;
    max_idx = (uint64_t)(first_idx + count - 1);
  }
  if (!glc_attr_prep(&fa[GLC_FAST_POS], pos, max_idx, GL_FLOAT, 2, 4)) return 0;
  if (!glc_attr_prep(&fa[GLC_FAST_NOR], nor, max_idx, GL_FLOAT, 3, 3)) return 0;
  if (!glc_attr_prep(&fa[GLC_FAST_UV], uv, max_idx, GL_FLOAT, 1, 4)) return 0;
  fa[GLC_FAST_COL].ok = 0;
  if (col->enabled) {
    if (col->type == GL_FLOAT) {
      if (!glc_attr_prep(&fa[GLC_FAST_COL], col, max_idx, GL_FLOAT, 3, 4)) return 0;
    } else if (col->type == GL_UNSIGNED_BYTE) {
      if (!glc_attr_prep(&fa[GLC_FAST_COL], col, max_idx, GL_UNSIGNED_BYTE, 3, 4)) return 0;
    } else {
      return 0;
    }
  }
  if (mode == GL_TRIANGLES) {
    ntri = count / 3;
    nout = ntri * 3;
  } else {
    ntri = count / 4;
    nout = ntri * 6;
  }
  if (nout <= 0) return 1;
  if (!vbuf_reserve(nout) || !seg_reserve(1)) return 0;
  if (g_segcount == 0 || g_segs[g_segcount - 1].mode != GL_TRIANGLES ||
      g_segs[g_segcount - 1].start + g_segs[g_segcount - 1].count != g_vcount) {
    g_segs[g_segcount].start = g_vcount;
    g_segs[g_segcount].count = 0;
    g_segs[g_segcount].mode = GL_TRIANGLES;
    g_segcount++;
  }
  seg = &g_segs[g_segcount - 1];
  if (mode == GL_TRIANGLES) {
    for (i = 0; i < nout; i++) {
      uint32_t idx = indexed ? glc_idx_at(idxp, idx_type, i)
                             : (uint32_t)(first_idx + i);
      glc_fill_vertex(&g_vbuf[g_vcount++], idx, fa, cc);
    }
  } else {
    for (i = 0; i < ntri; i++) {
      uint32_t q[4];
      int k;
      for (k = 0; k < 4; k++)
        q[k] = indexed ? glc_idx_at(idxp, idx_type, i * 4 + k)
                       : (uint32_t)(first_idx + i * 4 + k);
      glc_fill_vertex(&g_vbuf[g_vcount++], q[0], fa, cc);
      glc_fill_vertex(&g_vbuf[g_vcount++], q[1], fa, cc);
      glc_fill_vertex(&g_vbuf[g_vcount++], q[2], fa, cc);
      glc_fill_vertex(&g_vbuf[g_vcount++], q[0], fa, cc);
      glc_fill_vertex(&g_vbuf[g_vcount++], q[2], fa, cc);
      glc_fill_vertex(&g_vbuf[g_vcount++], q[3], fa, cc);
    }
  }
  seg->count += nout;
  return 1;
}

/* Host-only draw-config diagnostic (SREC_GL_DRAW_LOG=1): prints the first 40
 * client-array draws so the fast path's coverage can be checked on real
 * frames.  Compiled out of the Android build. */
#if defined(_WIN32) && !defined(__ANDROID__)
extern __declspec(dllimport) unsigned long __stdcall GetEnvironmentVariableA(
    const char *, char *, unsigned long);
static int gl_drawlog_state = -1;
static unsigned gl_drawlog_n;
static int gl_drawlog_on(void) {
  if (gl_drawlog_state < 0) {
    char b[8];
    gl_drawlog_state = (GetEnvironmentVariableA("SREC_GL_DRAW_LOG", b, sizeof b) &&
                        b[0] == '1') ? 1 : 0;
  }
  return gl_drawlog_state;
}
static void gl_drawlog(const char *what, uint32_t mode, int count, uint32_t type) {
  if (!gl_drawlog_on() || gl_drawlog_n >= 40u) return;
  gl_drawlog_n++;
  glc_logf("drawlog #%u %s mode=0x%x count=%d type=0x%x | pos[%d %x st%d] "
           "nor[%d %x st%d] col[%d %x sz%d st%d] uv[%d %x st%d] tex=%d",
           gl_drawlog_n, what, (unsigned)mode, count, (unsigned)type,
           glc_st.client[GLC_ATTR_POS].enabled, (unsigned)glc_st.client[GLC_ATTR_POS].type,
           glc_st.client[GLC_ATTR_POS].stride,
           glc_st.client[GLC_ATTR_NORMAL].enabled, (unsigned)glc_st.client[GLC_ATTR_NORMAL].type,
           glc_st.client[GLC_ATTR_NORMAL].stride,
           glc_st.client[GLC_ATTR_COLOR].enabled, (unsigned)glc_st.client[GLC_ATTR_COLOR].type,
           glc_st.client[GLC_ATTR_COLOR].size, glc_st.client[GLC_ATTR_COLOR].stride,
           glc_st.client[GLC_ATTR_UV0].enabled, (unsigned)glc_st.client[GLC_ATTR_UV0].type,
           glc_st.client[GLC_ATTR_UV0].stride,
           glc_st.client[GLC_ATTR_UV0].enabled ? 1 : 0);
}
#else
static void gl_drawlog(const char *what, uint32_t mode, int count, uint32_t type) {
  (void)what; (void)mode; (void)count; (void)type;
}
#endif

/* Feed a whole indexed/strided stream through the primitive assembler. */
static void draw_stream(uint32_t mode, int count, const uint32_t *indices,
                        int stride_indices) {
  int i;
  uint32_t save_mode = g_begin_mode;
  int save_n = g_prim_n;
  uint32_t save_begin = g_begin_mode;
  int save_in = g_in_begin;
  glc_vertex v;
  if (count <= 0) return;
  if (!glc_st.client[GLC_ATTR_POS].enabled) {
    static int warn;
    glc_warn_once(&warn, "glDrawElements/Arrays: GL_VERTEX_ARRAY disabled");
    return;
  }
  g_begin_mode = mode;
  g_in_begin = 1;
  g_prim_n = 0;
  for (i = 0; i < count; i++) {
    int idx = indices ? (stride_indices ? (int)indices[i] : (int)indices[0]) : i;
    build_client_vertex(&v, idx);
    primitive_vertex(&v);
  }
  if (mode == GL_LINE_LOOP && g_prim_n >= 2) emit_line(&g_ring[0], &g_ring[1]);
  g_in_begin = (uint8_t)save_in;
  g_begin_mode = save_begin;
  g_prim_n = save_n;
  (void)save_mode;
}

void glc_draw_elements(uint32_t mode, int count, uint32_t type, uint32_t addr) {
  const uint8_t *p;
  uint32_t *tmp = NULL;
  int sz, i;
  if (count < 0) return;
  if (count == 0) return;
  switch (mode) {
    case GL_POINTS: case GL_LINES: case GL_LINE_STRIP: case GL_LINE_LOOP:
    case GL_TRIANGLES: case GL_TRIANGLE_STRIP: case GL_TRIANGLE_FAN:
    case GL_QUADS: case GL_QUAD_STRIP: case GL_POLYGON:
      break;
    default:
      glc_warn_once(&g_warn_bad_mode, "glDrawElements(mode 0x%X) ignored", mode);
      return;
  }
  sz = type_size(type);
  if (!sz) {
    glc_warn_once(&g_warn_bad_mode, "glDrawElements(index type 0x%X) ignored",
                  type);
    return;
  }
  p = glc_guest_ptr(addr, (uint32_t)count * (uint32_t)sz);
  if (!p) {
    glc_warn_once(&g_warn_bad_mode, "glDrawElements: index buffer out of range");
    return;
  }
  if (g_in_begin) glc_warn_once(&g_warn_begin_nest,
                                "glDrawElements inside glBegin ignored");
  if (g_in_begin) return;
  if (g_segcount > 4096) glc_flush_batch();
  gl_drawlog("DrawElements", mode, count, type);
  wl_draw_probe(mode, count, p, (int)type);
  if (wl_should_skip()) return;
  if (draw_stream_fast(mode, count, p, (int)type, 0)) {
    glc_flush_batch();
    return;
  }
  tmp = (uint32_t *)glc_alloc((size_t)count * sizeof(uint32_t));
  if (!tmp) return;
  for (i = 0; i < count; i++) {
    switch (type) {
      case GL_UNSIGNED_BYTE: tmp[i] = p[i]; break;
      case GL_UNSIGNED_SHORT: tmp[i] = ((const uint16_t *)(const void *)p)[i]; break;
      case GL_UNSIGNED_INT: tmp[i] = ((const uint32_t *)(const void *)p)[i]; break;
      default: tmp[i] = p[i]; break;
    }
  }
  draw_stream(mode, count, tmp, 1);
  glc_free(tmp);
  glc_flush_batch();
}

void glc_draw_arrays(uint32_t mode, int first, int count) {
  if (count <= 0) return;
  if (g_in_begin) return;
  if (first < 0) first = 0;
  gl_drawlog("DrawArrays", mode, count, 0u);
  if (draw_stream_fast(mode, count, NULL, 0, first)) {
    glc_flush_batch();
    return;
  }
  {
    int i;
    glc_vertex v;
    uint32_t save_begin = g_begin_mode;
    int save_n = g_prim_n;
    int save_in = g_in_begin;
    if (!glc_st.client[GLC_ATTR_POS].enabled) {
      static int warn;
      glc_warn_once(&warn, "glDrawArrays: GL_VERTEX_ARRAY disabled");
      return;
    }
    g_begin_mode = mode;
    g_in_begin = 1;
    g_prim_n = 0;
    for (i = 0; i < count; i++) {
      build_client_vertex(&v, first + i);
      primitive_vertex(&v);
    }
    if (mode == GL_LINE_LOOP && g_prim_n >= 2) emit_line(&g_ring[0], &g_ring[1]);
    g_in_begin = (uint8_t)save_in;
    g_begin_mode = save_begin;
    g_prim_n = save_n;
  }
  glc_flush_batch();
}

/* ====================================================================== */
/* glRasterPos / glDrawPixels                                             */
/* ====================================================================== */
void glc_raster_pos2i(int x, int y) {
  GLC_LIST_ONLY(GLL_RASTERPOS, x, y, 0, NULL, 0);
  glc_st.raster_pos[0] = (float)x;
  glc_st.raster_pos[1] = (float)y;
  glc_st.raster_pos[2] = 0.0f;
  glc_st.raster_pos[3] = 1.0f;
  glc_st.raster_valid = 1;
}

void glc_raster_pos3f(float x, float y, float z) {
  glc_raster_pos2i((int)x, (int)y);
  glc_st.raster_pos[2] = z;
}

void glc_raster_pos4f(float x, float y, float z, float w) {
  glc_raster_pos3f(x, y, z);
  glc_st.raster_pos[3] = w;
}

/* glDrawPixels: draw a host pixel rectangle at the current raster position,
 * in the current modelview/projection space, through a scratch texture.  This
 * is an approximation of the GL 1.1 pixel path (which bypasses the geometry
 * pipeline): it is used by the engine for the loading screen / video blits,
 * where an ortho projection mapping pixels 1:1 to the viewport is in effect. */

void glc_draw_pixels(int width, int height, uint32_t format, uint32_t type,
                     uint32_t guest_addr) {
  uint8_t *rgba;
  uint32_t need;
  const uint8_t *src;
  static int warn;
  uint32_t id = 0;

  if (width <= 0 || height <= 0) return;
  srec_sg_dims("gl:DrawPixels", 0u, "pixels", (uint32_t)width,
               (uint32_t)height);
  if (type != GL_UNSIGNED_BYTE)
    glc_warn_once(&warn, "glDrawPixels(type 0x%X) approximated (byte path)", type);
  need = glc_texture_source_bytes(format, type, width, height);
  if (!need) return;
  src = glc_guest_ptr(guest_addr, need);
  if (!src) {
    glc_warn_once(&warn, "glDrawPixels: source 0x%X+%u out of range", guest_addr,
                  need);
    return;
  }
  rgba = glc_texture_unpack_rgba(format, type, width, height, src, width * 4);
  if (!rgba) return;
  if (!glc_dev()) {
    glc_free(rgba);
    return;
  }
  /* Upload into a transient texture object and draw a quad through the normal
   * immediate-mode path, so all state handling stays in one place.  The quad
   * is placed at the GL raster position in the current object space, which is
   * what the engine's 2D blits (loading screens, video frames) expect. */
  glc_gen_textures(1, &id);
  if (!id) {
    glc_free(rgba);
    return;
  }
  {
    uint32_t save_bound = glc_st.a.bound_tex[glc_st.active_unit];
    int save_min = GL_NEAREST, save_mag = GL_NEAREST;
    glc_texture_upload_rgba(id, 0, width, height, rgba, 0);
    glc_st.a.bound_tex[glc_st.active_unit] = id;
    (void)save_min;
    (void)save_mag;
    {
      float x0 = glc_st.raster_pos[0], y0 = glc_st.raster_pos[1];
      float x1 = x0 + (float)width, y1 = y0 + (float)height;
      glc_begin(GL_QUADS);
      glc_tex_coord2f(0.0f, 0.0f); glc_vertex3f(x0, y0, 0.0f);
      glc_tex_coord2f(1.0f, 0.0f); glc_vertex3f(x1, y0, 0.0f);
      glc_tex_coord2f(1.0f, 1.0f); glc_vertex3f(x1, y1, 0.0f);
      glc_tex_coord2f(0.0f, 1.0f); glc_vertex3f(x0, y1, 0.0f);
      glc_end();
    }
    glc_flush_batch();
    glc_st.a.bound_tex[glc_st.active_unit] = save_bound;
  }
  glc_delete_textures(1, &id);
  glc_free(rgba);
}
