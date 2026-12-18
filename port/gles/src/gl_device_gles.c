/* gl_device_gles.c -- the real EGL / OpenGL ES 3.0 backend.
 *
 * This is the only translation unit in the layer that includes a GL header or
 * references a GL symbol.  Everything above it goes through the glc_backend
 * vtable, which is what lets the same code run
 *   - on the device against GLES3, and
 *   - in the x86-64 host unit test with no GL at all (a recording stub).
 *
 * Context ownership
 * -----------------
 * The layer does not create the EGL context: port/android/jni/render_gles.c
 * already does that from the JNI surface callbacks and leaves it current.  The
 * backend therefore keys entirely off eglGetCurrentContext():
 *
 *   is_current() -> eglGetCurrentContext() != EGL_NO_CONTEXT
 *
 * so the moment the platform makes a context current the whole layer starts
 * issuing real GL, and while there is none every entry point stays inert.  A
 * port that wants to own the context itself only has to call
 * eglMakeCurrent() before the first frame; glc_set_native_window() is provided
 * for platforms that prefer to route it through this layer instead.
 */
#if defined(__ANDROID__) || defined(GLC_HAVE_GLES3)

#include <EGL/egl.h>
#include <GLES3/gl3.h>

#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

#include "gl_compat.h"


/* --- GLES call census (read-only instrumentation, docs/evidence/level_render.md) --- */
unsigned glc_c_draw_elems, glc_c_draw_arrays, glc_c_bindtex, glc_c_enable,
         glc_c_clear, glc_c_present, glc_c_tex_image, glc_c_tex_sub,
         glc_c_buf_data;
unsigned long long glc_b_tex_image, glc_b_tex_sub, glc_b_buf_data;
void glc_census_report(void);

/* ====================================================================== */
/* Present / framebuffer diagnostics (docs/evidence/fb_capture.md)          */
/* ====================================================================== */
/* The question this answers on the phone: what does the engine actually put
 * into the framebuffer it presents?  The engine's frame boundary is
 * SwapBuffers -> glc_present() -> gles_swap_buffers(); that is the only moment
 * at which the truth exists.  The host harness is headless (glReadPixels there
 * returns zeros) and an Android screen grab only shows the composited result.
 *
 * What is measured, in the order the evidence needs it:
 *
 *   1. the *currently bound* framebuffer read just after the last draw and
 *      before eglSwapBuffers   -> "what the engine drew",
 *   2. framebuffer 0 read before the swap  -> "what the surface will present",
 *   3. framebuffer 0 read after the swap   -> the after-swap retry (EGL leaves
 *      the back buffer's content undefined, so this can only ever be a control),
 *   and a single fb-target verdict line compares them: bound-non-clear with a
 *   clear default framebuffer means the engine draws into an FBO and presents
 *   the empty default surface (target mismatch); both clear means nothing wrote.
 *
 * Around that, three cheap trace levels (same switch):
 *   - fb-state  : GL state at present, presents 1..5 and every 300,
 *   - fb-draw   : GL state at draw time on the frames that get captured,
 *   - fb-bisect : one-pixel readback after the clear and after every draw of
 *                 those frames; "draw#n changed=0" names the first silent draw.
 *
 * The capture schedule is presents 60, 120, 180 and then every 300, at most
 * FB_CAP_MAX captures; the images are written into the app's files directory
 * (fb_<n>.png/.ppm plus _bound/_post variants) which `adb shell run-as` reads.
 *
 * Force switches (marker file in the capture dir, or SREC_* environment for a
 * host run; default off, each logs once when it is active):
 *   srec_gl_noblend / SREC_GL_FORCE_NOBLEND   glDisable(GL_BLEND) before each draw
 *   srec_gl_noscissor / SREC_GL_FORCE_NOSCISSOR glDisable(GL_SCISSOR_TEST)
 *   srec_gl_nodepth / SREC_GL_FORCE_NODEPTH   glDisable(GL_DEPTH_TEST)
 *   srec_gl_quad / SREC_GL_QUAD_OVERRIDE      vertex shader emits a screen quad
 *   srec_gl_constfrag / SREC_GL_CONSTFRAG     fragment shader emits magenta
 * and srec_fb_off / SREC_FB_DUMP=0 disables the whole diagnostic,
 * srec_fb_dump forces it on (default: on, this is the grey-screen build). */
#define FB_CAP_MAX      10u   /* hard bound on stored captures                 */
#define FB_STRIP_ROWS   32    /* rows per glReadPixels call                    */
#define FB_MAX_DIM      640   /* stored image is downsampled to this           */
#define FB_HASH_BITS    16    /* 65536-entry exact distinct-colour set         */
#define FB_HASH_SIZE    (1u << FB_HASH_BITS)
#define FB_PPM_MAX      260   /* path buffer for one capture file              */

/* Deliberately in .rodata: `llvm-strings libenclave_port.so | grep fb-capture`
 * is how the packaged APK is checked (clang otherwise folds the short log
 * strings it can constant-fold into immediate stores in .text). */
const char glc_fb_capture_marker[] __attribute__((used)) =
    "fb-capture diagnostics v2: fb-capture #<n> default|bound|post w= h= "
    "step= distinct= mean= nonblack= px= ctr= err= path= | fb-target #<n> "
    "bound_fb= bound_nonblack= default_nonblack= post_nonblack= verdict= | "
    "fb-state #<n> fb= fbs= prog= wrmask= blend= scissor= box= depth= vp= "
    "draws= ctx= | fb-draw #<n> mode= count= vbo= | fb-bisect clear|draw#<n> "
    "changed= rgb= a= | fb-attrib idx= size= type= stride= off= | fb-diag: "
    "ENABLED noblend noscissor nodepth quad constfrag magentatex | texdiag: "
    "upload subupload copytex bind known route dxt conv native fnv distinct | "
    "gltex # gltexsub # glcopytex # pre=0x err= tex0= tex1= samplers=";

typedef struct fb_switches {
  int resolved;
  int enabled;                  /* capture + trace                           */
  int noblend, noscissor, nodepth;
  int quad, constfrag;
  int magentatex;               /* bind a magenta 1x1 texture before draws   */
} fb_switches;

typedef struct fb_image {
  unsigned w, h, step, ow, oh;  /* surface size + stored (downsampled) size   */
  unsigned distinct;            /* exact colours, or a lower bound if '+'     */
  int saturated;                /* distinct set overflowed                    */
  unsigned long long nonblack, total;
  unsigned mean100;             /* mean of all RGB channels, 0..25500         */
  unsigned px, ctr;             /* bottom-left and centre colours (0xRRGGBB)  */
  int err;                      /* GL error observed after the readback       */
} fb_image;

static fb_switches g_fb_sw;
static char g_fb_dir[192];
static unsigned g_fb_presents;   /* glc_present() calls seen so far           */
static unsigned g_fb_captures;   /* capture frames handled                    */
static unsigned g_fb_draws_prev; /* draw census at the previous present       */
static uint32_t g_fb_hash[FB_HASH_SIZE];

/* bisect/probe state: armed for one frame, re-armed for the next capture */
static int g_fb_armed;
static unsigned g_fb_draw_no;
static unsigned g_fb_attrib_no;
static unsigned g_fb_detail_lines;
static unsigned g_fb_last_rgb;
static int g_fb_have_last;

/* pre-swap numbers kept for the post-swap tick (fb-target verdict) */
static struct {
  int active;
  unsigned index;
  unsigned bound_fb;
  unsigned bound_nb100;
  unsigned def_nb100;
} g_fb_pre;

/* --- tiny formatter (glc_logf only takes %s here, so build the line) --- */
static char *fb_str(char *p, const char *s) {
  while (*s) *p++ = *s++;
  return p;
}

static char *fb_dec(char *p, unsigned v) {
  char t[12];
  int n = 0;
  do {
    t[n++] = (char)('0' + (int)(v % 10u));
    v /= 10u;
  } while (v);
  while (n) *p++ = t[--n];
  return p;
}

static char *fb_fix2(char *p, unsigned hundredths) {
  unsigned f;
  p = fb_dec(p, hundredths / 100u);
  *p++ = '.';
  f = hundredths % 100u;
  *p++ = (char)('0' + (int)(f / 10u));
  *p++ = (char)('0' + (int)(f % 10u));
  return p;
}

static char *fb_hex(char *p, unsigned v, int digits) {
  static const char hx[] = "0123456789abcdef";
  int i;
  for (i = digits - 1; i >= 0; i--) *p++ = hx[(v >> (4 * i)) & 0xFu];
  return p;
}

static char *fb_hex64(char *p, unsigned long long v) {
  p = fb_hex(p, (unsigned)(v >> 32), 8);
  return fb_hex(p, (unsigned)(v & 0xFFFFFFFFull), 8);
}

/* --- directory + switches --- */
void glc_set_capture_dir(const char *dir) {
  int i = 0;
  if (!dir) return;
  while (dir[i] && i < (int)sizeof g_fb_dir - 1) {
    g_fb_dir[i] = dir[i];
    i++;
  }
  g_fb_dir[i] = 0;
  g_fb_sw.resolved = 0;             /* re-resolve the marker files */
}

/* env var set to anything but "0"/empty, or the marker file exists */
static int fb_flag(const char *env, const char *marker) {
  const char *v = getenv(env);
  char m[sizeof g_fb_dir + 40];
  if (v && v[0] && !(v[0] == '0' && v[1] == 0)) return 1;
  if (!g_fb_dir[0]) return 0;
  snprintf(m, sizeof m, "%s/%s", g_fb_dir, marker);
  return access(m, F_OK) == 0;
}

/* Widescreen-client kill switch (task-13).  user32.c normally makes the
 * engine's top-level client wide to match the EGL surface's aspect (the 3D
 * level then fills the screen; the 2D/menu/video passes keep their centred
 * 4:3 view).  A marker file srec_wide_off in the capture/files dir (or
 * SREC_WIDE_OFF=1) keeps the old engine-sized 16:9 client, so both variants
 * can be A/B-tested on the device without a rebuild.  Default: wide on.
 * Read once from window_create (Android) through user32.c. */
int glc_wide_client_enabled(void) {
  static int cached = -1;
  const char *v;
  const char *dir;
  char m[sizeof g_fb_dir + 40];
  if (cached >= 0) return cached;
  v = getenv("SREC_WIDE_OFF");
  if (v && v[0] && !(v[0] == '0' && v[1] == 0)) return cached = 0;
  dir = g_fb_dir[0] ? g_fb_dir : "/data/data/org.enclave.port/files";
  snprintf(m, sizeof m, "%s/srec_wide_off", dir);
  cached = (access(m, F_OK) == 0) ? 0 : 1;
  return cached;
}

static void fb_config_log(void) {
  char line[320];
  char *p = line;
  p = fb_str(p, "fb-diag: ");
  p = fb_str(p, g_fb_sw.enabled ? "ENABLED" : "disabled");
  p = fb_str(p, " dir=");
  p = fb_str(p, g_fb_dir);
  p = fb_str(p, " schedule=60,120,180,+300 max=");
  p = fb_dec(p, FB_CAP_MAX);
  p = fb_str(p, " noblend=");
  *p++ = (char)('0' + g_fb_sw.noblend);
  p = fb_str(p, " noscissor=");
  *p++ = (char)('0' + g_fb_sw.noscissor);
  p = fb_str(p, " nodepth=");
  *p++ = (char)('0' + g_fb_sw.nodepth);
  p = fb_str(p, " quad=");
  *p++ = (char)('0' + g_fb_sw.quad);
  p = fb_str(p, " constfrag=");
  *p++ = (char)('0' + g_fb_sw.constfrag);
  p = fb_str(p, " magentatex=");
  *p++ = (char)('0' + g_fb_sw.magentatex);
  *p = 0;
  glc_logf("%s", line);
}

static void fb_resolve(void) {
  if (g_fb_sw.resolved) return;
  if (!g_fb_dir[0]) {
    /* The documented fallback when Java did not hand the files dir over. */
    static const char def[] = "/data/data/org.enclave.port/files";
    int i = 0;
    while (def[i] && i < (int)sizeof g_fb_dir - 1) {
      g_fb_dir[i] = def[i];
      i++;
    }
    g_fb_dir[i] = 0;
  }
  g_fb_sw.enabled = 1;
  if (fb_flag("SREC_FB_DUMP_OFF", "srec_fb_off")) g_fb_sw.enabled = 0;
  if (fb_flag("SREC_FB_DUMP", "srec_fb_dump")) g_fb_sw.enabled = 1;
  g_fb_sw.noblend = fb_flag("SREC_GL_FORCE_NOBLEND", "srec_gl_noblend");
  g_fb_sw.noscissor = fb_flag("SREC_GL_FORCE_NOSCISSOR", "srec_gl_noscissor");
  g_fb_sw.nodepth = fb_flag("SREC_GL_FORCE_NODEPTH", "srec_gl_nodepth");
  g_fb_sw.quad = fb_flag("SREC_GL_QUAD_OVERRIDE", "srec_gl_quad");
  g_fb_sw.constfrag = fb_flag("SREC_GL_CONSTFRAG", "srec_gl_constfrag");
  g_fb_sw.magentatex = fb_flag("SREC_GL_MAGENTATEX", "srec_gl_magentatex");
  g_fb_sw.resolved = 1;
  fb_config_log();
  if (g_fb_sw.quad || g_fb_sw.constfrag)
    glc_shader_override(g_fb_sw.quad, g_fb_sw.constfrag);
}

/* ---------------------------------------------------------------------- */
/* Readback                                                               */
/* ---------------------------------------------------------------------- */
/* Read framebuffer `fbid` (0 = the default one), summarise every pixel and,
 * when `keep` is set, also keep a downsampled top-down RGBA copy. */
static int fb_collect(int fbid, int keep, uint8_t **out_img, fb_image *s) {
  EGLDisplay dpy = eglGetCurrentDisplay();
  EGLSurface surf = eglGetCurrentSurface(EGL_DRAW);
  EGLint sw = 0, sh = 0;
  GLint old_fb = 0;
  uint8_t *img = NULL, *strip;
  unsigned long long sr = 0, sg = 0, sb = 0;
  unsigned maxdim;
  int y, r, x, ok = 0;
  unsigned px = 0, ctr = 0;

  memset(s, 0, sizeof *s);
  if (out_img) *out_img = NULL;
  if (dpy == EGL_NO_DISPLAY || surf == EGL_NO_SURFACE) return 0;
  if (!eglQuerySurface(dpy, surf, EGL_WIDTH, &sw) ||
      !eglQuerySurface(dpy, surf, EGL_HEIGHT, &sh))
    return 0;
  if (sw <= 0 || sh <= 0) return 0;

  s->w = (unsigned)sw;
  s->h = (unsigned)sh;
  maxdim = (unsigned)(sw > sh ? sw : sh);
  s->step = 1u + (maxdim - 1u) / FB_MAX_DIM;
  s->ow = ((unsigned)sw + s->step - 1u) / s->step;
  s->oh = ((unsigned)sh + s->step - 1u) / s->step;
  strip = (uint8_t *)glc_alloc((size_t)sw * FB_STRIP_ROWS * 4u);
  if (!strip) return 0;
  if (keep) {
    img = (uint8_t *)glc_alloc((size_t)s->ow * (size_t)s->oh * 4u);
    if (!img) {
      glc_free(strip);
      return 0;
    }
    memset(img, 0, (size_t)s->ow * (size_t)s->oh * 4u);
  }
  memset(g_fb_hash, 0, sizeof g_fb_hash);

  glGetIntegerv(GL_FRAMEBUFFER_BINDING, &old_fb);
  if ((int)old_fb != fbid) glBindFramebuffer(GL_FRAMEBUFFER, (GLuint)fbid);
  glFinish();                        /* the frame is complete before we read */
  glPixelStorei(GL_PACK_ALIGNMENT, 1);
  for (y = 0; y < (int)s->h; y += FB_STRIP_ROWS) {
    int rows = (int)s->h - y;
    if (rows > FB_STRIP_ROWS) rows = FB_STRIP_ROWS;
    glReadPixels(0, y, sw, rows, GL_RGBA, GL_UNSIGNED_BYTE, strip);
    for (r = 0; r < rows; r++) {
      const uint8_t *row = strip + (size_t)r * (size_t)sw * 4u;
      unsigned yy = (unsigned)(y + r);
      for (x = 0; x < (int)s->w; x++) {
        const uint8_t *pix = row + (size_t)x * 4u;
        unsigned rgb, hh;
        unsigned probe;
        int placed = 0;
        s->total++;
        sr += pix[0];
        sg += pix[1];
        sb += pix[2];
        if (pix[0] | pix[1] | pix[2]) s->nonblack++;
        rgb = ((unsigned)pix[0] << 16) | ((unsigned)pix[1] << 8) | pix[2];
        if (yy == 0u && x == 0) px = rgb;                       /* bottom-left */
        if (yy == s->h / 2u && (unsigned)x == s->w / 2u) ctr = rgb;  /* centre */
        hh = (rgb * 2654435761u) >> (32 - FB_HASH_BITS);
        for (probe = 0; probe < 8u; probe++) {
          uint32_t *slot = &g_fb_hash[(hh + probe) & (FB_HASH_SIZE - 1u)];
          if (*slot == rgb + 1u) {
            placed = 1;
            break;
          }
          if (*slot == 0u) {
            *slot = rgb + 1u;
            s->distinct++;
            placed = 1;
            break;
          }
        }
        if (!placed) s->saturated = 1;
        if (img && (yy % s->step) == 0u && ((unsigned)x % s->step) == 0u) {
          size_t oy = (size_t)(s->oh - 1u - yy / s->step);   /* PNG is top-down */
          size_t ox = (size_t)((unsigned)x / s->step);
          memcpy(img + (oy * (size_t)s->ow + ox) * 4u, pix, 4u);
        }
      }
    }
  }
  s->err = (int)glGetError();
  if ((int)old_fb != fbid) glBindFramebuffer(GL_FRAMEBUFFER, (GLuint)old_fb);
  s->px = px;
  s->ctr = ctr;
  s->mean100 = s->total
                   ? (unsigned)(((sr + sg + sb) * 100ull) / (3ull * s->total))
                   : 0u;
  if (img) {
    if (out_img) {
      *out_img = img;
    } else {
      glc_free(img);
    }
  }
  glc_free(strip);
  ok = 1;
  return ok;
}

/* ---------------------------------------------------------------------- */
/* Writing one capture                                                    */
/* ---------------------------------------------------------------------- */
static void fb_store_image(const char *tag, unsigned index, const uint8_t *img,
                           const fb_image *s) {
  char png_path[FB_PPM_MAX], ppm_path[FB_PPM_MAX];
  char line[320];
  char *p;
  int wrote = 0;

  snprintf(png_path, sizeof png_path, "%s/fb_%u%s.png", g_fb_dir, index, tag);
  snprintf(ppm_path, sizeof ppm_path, "%s/fb_%u%s.ppm", g_fb_dir, index, tag);
  {
    size_t len = 0;
    uint8_t *png = glc_png_encode(img, (int)s->ow, (int)s->oh, &len);
    if (png) {
      FILE *f = fopen(png_path, "wb");
      if (f) {
        if (fwrite(png, 1, len, f) == len) wrote = 1;
        fclose(f);
      }
      glc_free(png);
    }
  }
  /* A PPM next to the PNG: uncompressed RGB, readable by anything even if a
   * viewer rejects the stored-deflate PNG. */
  {
    uint8_t *rowbuf = (uint8_t *)glc_alloc((size_t)s->ow * 3u);
    if (rowbuf) {
      FILE *f = fopen(ppm_path, "wb");
      if (f) {
        unsigned oy;
        fprintf(f, "P6\n%u %u\n255\n", s->ow, s->oh);
        for (oy = 0; oy < s->oh; oy++) {
          const uint8_t *src = img + (size_t)oy * (size_t)s->ow * 4u;
          unsigned ox;
          for (ox = 0; ox < s->ow; ox++) {
            rowbuf[(size_t)ox * 3u + 0u] = src[(size_t)ox * 4u + 0u];
            rowbuf[(size_t)ox * 3u + 1u] = src[(size_t)ox * 4u + 1u];
            rowbuf[(size_t)ox * 3u + 2u] = src[(size_t)ox * 4u + 2u];
          }
          fwrite(rowbuf, 1, (size_t)s->ow * 3u, f);
        }
        fclose(f);
      }
      glc_free(rowbuf);
    }
  }

  p = line;
  p = fb_str(p, "fb-capture #");
  p = fb_dec(p, index);
  p = fb_str(p, " ");
  p = fb_str(p, *tag ? tag + 1 : "default");
  p = fb_str(p, " w=");
  p = fb_dec(p, s->w);
  p = fb_str(p, " h=");
  p = fb_dec(p, s->h);
  p = fb_str(p, " step=");
  p = fb_dec(p, s->step);
  p = fb_str(p, " distinct=");
  p = fb_dec(p, s->distinct);
  if (s->saturated) *p++ = '+';
  p = fb_str(p, " mean=");
  p = fb_fix2(p, s->mean100);
  p = fb_str(p, " nonblack=");
  p = fb_fix2(p, s->total ? (unsigned)((s->nonblack * 10000ull) / s->total) : 0u);
  p = fb_str(p, " px=");
  p = fb_hex(p, s->px, 6);
  p = fb_str(p, " ctr=");
  p = fb_hex(p, s->ctr, 6);
  p = fb_str(p, " err=0x");
  p = fb_hex(p, (unsigned)s->err & 0xFFu, 1);
  p = fb_str(p, " path=");
  p = fb_str(p, wrote ? png_path : "(write failed)");
  *p = 0;
  glc_logf("%s", line);
}

/* --- the capture itself: bound FB, default FB, then the post-swap retry --- */
static void fb_capture_pre(unsigned index) {
  fb_image def, bound;
  uint8_t *img = NULL;
  GLint fb = 0;
  int bound_is_default;

  glGetIntegerv(GL_FRAMEBUFFER_BINDING, &fb);
  bound_is_default = (fb == 0);

  /* (1) the default framebuffer: what eglSwapBuffers() will put on screen */
  if (fb_collect(0, 1, &img, &def)) {
    fb_store_image("", index, img, &def);
    glc_free(img);
  }
  /* (2) the bound framebuffer: what the engine's passes actually drew into */
  if (bound_is_default) {
    bound = def;
  } else if (fb_collect((int)fb, 1, &img, &bound)) {
    fb_store_image("_bound", index, img, &bound);
    glc_free(img);
  } else {
    memset(&bound, 0, sizeof bound);
  }

  g_fb_pre.active = 1;
  g_fb_pre.index = index;
  g_fb_pre.bound_fb = (unsigned)fb;
  g_fb_pre.bound_nb100 =
      bound.total ? (unsigned)((bound.nonblack * 10000ull) / bound.total) : 0u;
  g_fb_pre.def_nb100 =
      def.total ? (unsigned)((def.nonblack * 10000ull) / def.total) : 0u;
}

static void fb_capture_post(void) {
  fb_image post;
  uint8_t *img = NULL;
  unsigned post_nb100 = 0;
  const char *verdict;
  char line[320];
  char *p;

  if (!g_fb_pre.active) return;
  g_fb_pre.active = 0;
  if (fb_collect(0, 1, &img, &post)) {
    fb_store_image("_post", g_fb_pre.index, img, &post);
    glc_free(img);
    post_nb100 = post.total
                     ? (unsigned)((post.nonblack * 10000ull) / post.total)
                     : 0u;
  }
  if (g_fb_pre.bound_fb != 0 && g_fb_pre.bound_nb100 > 0 &&
      g_fb_pre.def_nb100 == 0)
    verdict = "target-mismatch";     /* drew into an FBO, present the default */
  else if (g_fb_pre.bound_nb100 == 0 && g_fb_pre.def_nb100 == 0)
    verdict = "nothing-wrote";
  else if (g_fb_pre.def_nb100 > 0)
    verdict = "default-fb-has-content";
  else
    verdict = "post-only";

  p = line;
  p = fb_str(p, "fb-target #");
  p = fb_dec(p, g_fb_pre.index);
  p = fb_str(p, " bound_fb=");
  p = fb_dec(p, g_fb_pre.bound_fb);
  p = fb_str(p, " bound_nonblack=");
  p = fb_fix2(p, g_fb_pre.bound_nb100);
  p = fb_str(p, " default_nonblack=");
  p = fb_fix2(p, g_fb_pre.def_nb100);
  p = fb_str(p, " post_nonblack=");
  p = fb_fix2(p, post_nb100);
  p = fb_str(p, " verdict=");
  p = fb_str(p, verdict);
  *p = 0;
  glc_logf("%s", line);
}

/* ---------------------------------------------------------------------- */
/* GL state, at present and at draw time                                  */
/* ---------------------------------------------------------------------- */
/* Appends the fragment both fb-state and fb-draw share.  Everything in it is
 * a GL query, so it reflects what GLES believes, not our shadow. */
static char *fb_append_glstate(char *p) {
  GLint fb = 0, fbs = 0, prog = 0, vbo = 0, vp[4] = {0, 0, 0, 0};
  GLint box[4] = {0, 0, 0, 0}, bsrc = 0, bdst = 0, dfunc = 0;
  GLboolean wrm[4] = {1, 1, 1, 1};
  GLfloat dclr = 1.0f;
  int depth, blend, scissor;
  unsigned long long ctx = (unsigned long long)(uintptr_t)eglGetCurrentContext();

  glGetIntegerv(GL_FRAMEBUFFER_BINDING, &fb);
  fbs = (GLint)glCheckFramebufferStatus(GL_FRAMEBUFFER);
  glGetIntegerv(GL_CURRENT_PROGRAM, &prog);
  glGetIntegerv(GL_ARRAY_BUFFER_BINDING, &vbo);
  glGetBooleanv(GL_COLOR_WRITEMASK, wrm);
  blend = glIsEnabled(GL_BLEND) ? 1 : 0;
  glGetIntegerv(GL_BLEND_SRC_RGB, &bsrc);
  glGetIntegerv(GL_BLEND_DST_RGB, &bdst);
  scissor = glIsEnabled(GL_SCISSOR_TEST) ? 1 : 0;
  glGetIntegerv(GL_SCISSOR_BOX, box);
  depth = glIsEnabled(GL_DEPTH_TEST) ? 1 : 0;
  glGetIntegerv(GL_DEPTH_FUNC, &dfunc);
  glGetFloatv(GL_DEPTH_CLEAR_VALUE, &dclr);
  glGetIntegerv(GL_VIEWPORT, vp);

  p = fb_str(p, " fb=");
  p = fb_dec(p, (unsigned)fb);
  p = fb_str(p, " fbs=");
  p = fb_dec(p, (unsigned)fbs);
  p = fb_str(p, " prog=");
  p = fb_dec(p, (unsigned)prog);
  p = fb_str(p, " wrmask=");
  *p++ = (char)('0' + (wrm[0] ? 1 : 0));
  *p++ = (char)('0' + (wrm[1] ? 1 : 0));
  *p++ = (char)('0' + (wrm[2] ? 1 : 0));
  *p++ = (char)('0' + (wrm[3] ? 1 : 0));
  p = fb_str(p, " blend=");
  *p++ = (char)('0' + blend);
  *p++ = ',';
  p = fb_dec(p, (unsigned)bsrc);
  *p++ = ',';
  p = fb_dec(p, (unsigned)bdst);
  p = fb_str(p, " scissor=");
  *p++ = (char)('0' + scissor);
  p = fb_str(p, " box=");
  p = fb_dec(p, (unsigned)(box[0] < 0 ? 0 : box[0]));
  *p++ = ',';
  p = fb_dec(p, (unsigned)(box[1] < 0 ? 0 : box[1]));
  *p++ = ',';
  p = fb_dec(p, (unsigned)(box[2] < 0 ? 0 : box[2]));
  *p++ = ',';
  p = fb_dec(p, (unsigned)(box[3] < 0 ? 0 : box[3]));
  p = fb_str(p, " depth=");
  *p++ = (char)('0' + depth);
  *p++ = ',';
  p = fb_dec(p, (unsigned)dfunc);
  *p++ = ',';
  p = fb_fix2(p, (unsigned)(dclr * 100.0f));
  p = fb_str(p, " vbo=");
  p = fb_dec(p, (unsigned)vbo);
  p = fb_str(p, " vp=");
  p = fb_dec(p, (unsigned)(vp[0] < 0 ? 0 : vp[0]));
  *p++ = ',';
  p = fb_dec(p, (unsigned)(vp[1] < 0 ? 0 : vp[1]));
  *p++ = ',';
  p = fb_dec(p, (unsigned)(vp[2] < 0 ? 0 : vp[2]));
  *p++ = ',';
  p = fb_dec(p, (unsigned)(vp[3] < 0 ? 0 : vp[3]));
  p = fb_str(p, " ctx=");
  p = fb_hex64(p, ctx);
  return p;
}

static void fb_state_log(unsigned n, unsigned draws_since) {
  EGLDisplay dpy = eglGetCurrentDisplay();
  EGLSurface surf = eglGetCurrentSurface(EGL_DRAW);
  EGLint sw = 0, sh = 0;
  char line[320];
  char *p;

  if (dpy == EGL_NO_DISPLAY || surf == EGL_NO_SURFACE) return;
  if (!eglQuerySurface(dpy, surf, EGL_WIDTH, &sw) ||
      !eglQuerySurface(dpy, surf, EGL_HEIGHT, &sh))
    return;
  p = line;
  p = fb_str(p, "fb-state #");
  p = fb_dec(p, n);
  p = fb_str(p, " w=");
  p = fb_dec(p, (unsigned)sw);
  p = fb_str(p, " h=");
  p = fb_dec(p, (unsigned)sh);
  p = fb_append_glstate(p);
  {
    int i;
    for (i = 0; i < 2; i++) {
      int w = 0, h = 0, levels = 0, gv = 0;
      uint32_t ifmt = 0, gname = 0;
      uint32_t id = glc_st.a.bound_tex[i];
      glc_texture_describe(id, &w, &h, &ifmt, &levels, &gname, &gv);
      p = fb_str(p, i ? " tex1=" : " tex0=");
      p = fb_dec(p, id);
      *p++ = ',';
      p = fb_dec(p, gname);
      *p++ = ',';
      p = fb_dec(p, (unsigned)w);
      *p++ = 'x';
      p = fb_dec(p, (unsigned)h);
      p = fb_str(p, ",0x");
      p = fb_hex(p, ifmt, 4);
    }
  }
  p = fb_str(p, " draws=");
  p = fb_dec(p, draws_since);
  p = fb_str(p, " census=");
  p = fb_dec(p, glc_c_draw_elems + glc_c_draw_arrays);
  *p = 0;
  glc_logf("%s", line);
}

/* Per-unit texture state at draw time: the GL binding, the layer's logical
 * id for that unit (with base size/format), and the program's sampler uniform
 * value - i.e. does the shader sample the texture we think it samples. */
static char *fb_append_texstate(char *p) {
  GLint prog = 0, act = 0;
  int i;

  glGetIntegerv(GL_CURRENT_PROGRAM, &prog);
  glGetIntegerv(GL_ACTIVE_TEXTURE, &act);
  for (i = 0; i < 2; i++) {
    uint32_t id = glc_st.a.bound_tex[i];
    uint32_t ifmt = 0, gname = 0;
    int w = 0, h = 0, levels = 0, gv = 0, name = 0, samp = -1;
    glc_texture_describe(id, &w, &h, &ifmt, &levels, &gname, &gv);
    glActiveTexture((GLenum)(GL_TEXTURE0 + (unsigned)i));
    glGetIntegerv(GL_TEXTURE_BINDING_2D, &name);
    if (prog) {
      char nm[6];
      GLint loc;
      nm[0] = 'u';
      nm[1] = 'T';
      nm[2] = 'e';
      nm[3] = 'x';
      nm[4] = (char)('0' + i);
      nm[5] = 0;
      loc = glGetUniformLocation((GLuint)prog, nm);
      if (loc >= 0) {
        GLint v = -1;
        glGetUniformiv((GLuint)prog, loc, &v);
        samp = (int)v;
      }
    }
    p = fb_str(p, i ? " tex1=" : " tex0=");
    p = fb_dec(p, (unsigned)name);          /* real GL binding on that unit  */
    *p++ = ',';
    p = fb_dec(p, id);                      /* layer's logical id            */
    *p++ = ',';
    p = fb_dec(p, (unsigned)w);
    *p++ = 'x';
    p = fb_dec(p, (unsigned)h);
    p = fb_str(p, ",0x");
    p = fb_hex(p, ifmt, 4);
    p = fb_str(p, ",lv");
    p = fb_dec(p, (unsigned)levels);
    *p++ = ',';
    *p++ = (char)('0' + (gv ? 1 : 0));
    p = fb_str(p, ",smp");
    if (samp < 0) {
      p = fb_str(p, "?");
    } else {
      p = fb_dec(p, (unsigned)samp);
    }
  }
  glActiveTexture((GLenum)act);
  return p;
}

/* Draw-time state, once per draw on the frames that get captured. */
static void fb_draw_state_log(unsigned mode, int count, unsigned draw_no) {
  char line[320];
  char *p = line;
  p = fb_str(p, "fb-draw #");
  p = fb_dec(p, draw_no);
  p = fb_str(p, " mode=");
  p = fb_dec(p, mode);
  p = fb_str(p, " count=");
  p = fb_dec(p, (unsigned)(count < 0 ? 0 : count));
  p = fb_append_glstate(p);
  p = fb_append_texstate(p);
  *p = 0;
  glc_logf("%s", line);
}

/* ---------------------------------------------------------------------- */
/* Hooks called from the GL wrappers                                      */
/* ---------------------------------------------------------------------- */
/* One-pixel readback at the centre of the render area: cheap, and it names
 * the draw after which the framebuffer first has different content. */
static unsigned fb_sample_centre(void) {
  GLint vp[4] = {0, 0, 0, 0};
  int x, y;
  unsigned char px[4] = {0, 0, 0, 0};
  glGetIntegerv(GL_VIEWPORT, vp);
  if (vp[2] <= 0 || vp[3] <= 0) return 0;
  x = vp[0] + vp[2] / 2;
  y = vp[1] + vp[3] / 2;
  glReadPixels(x, y, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
  (void)glGetError();
  return ((unsigned)px[0] << 16) | ((unsigned)px[1] << 8) | px[2];
}

static void fb_bisect_sample(const char *what, unsigned n, unsigned mode,
                             int count) {
  unsigned rgb = fb_sample_centre();
  unsigned changed = (g_fb_have_last && rgb != g_fb_last_rgb) ? 1u : 0u;
  char line[240];
  char *p = line;

  p = fb_str(p, "fb-bisect ");
  p = fb_str(p, what);
  if (n) {
    p = fb_str(p, "#");
    p = fb_dec(p, n);
  }
  if (mode) {
    p = fb_str(p, " mode=");
    p = fb_dec(p, mode);
    p = fb_str(p, " count=");
    p = fb_dec(p, (unsigned)(count < 0 ? 0 : count));
  }
  p = fb_str(p, " changed=");
  *p++ = (char)('0' + changed);
  p = fb_str(p, " rgb=");
  p = fb_hex(p, rgb, 6);
  *p = 0;
  glc_logf("%s", line);
  g_fb_last_rgb = rgb;
  g_fb_have_last = 1;
}

/* The "silhouette / sampler" switch: bind a known 1x1 magenta texture to both
 * units and force the shader to REPLACE with it before every draw.  If the GUI
 * quads then come out magenta, the sampler path (unit bindings, uTex*On,
 * uTexMode*, alpha test) works and the fault is the texture objects/content;
 * if they stay grey, the fragment stage is not sampling what we bind. */
static unsigned g_fb_magenta_tex;

static unsigned fb_magenta_texture(void) {
  static const uint8_t px[4] = {255u, 0u, 255u, 255u};
  if (g_fb_magenta_tex) return g_fb_magenta_tex;
  glGenTextures(1, &g_fb_magenta_tex);
  if (!g_fb_magenta_tex) return 0;
  glBindTexture(GL_TEXTURE_2D, g_fb_magenta_tex);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
  glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 1, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE,
               px);
  return g_fb_magenta_tex;
}

static void fb_force_magenta_texture(void) {
  GLint prog = 0;
  unsigned tex = fb_magenta_texture();
  if (!tex) return;
  glGetIntegerv(GL_CURRENT_PROGRAM, &prog);
  glActiveTexture(GL_TEXTURE0);
  glBindTexture(GL_TEXTURE_2D, tex);
  glActiveTexture(GL_TEXTURE1);
  glBindTexture(GL_TEXTURE_2D, tex);
  glActiveTexture(GL_TEXTURE0);   /* the layer assumes unit 0 after binding */
  if (prog) {
    GLint l0 = glGetUniformLocation((GLuint)prog, "uTex0On");
    GLint l1 = glGetUniformLocation((GLuint)prog, "uTex1On");
    GLint m0 = glGetUniformLocation((GLuint)prog, "uTexMode0");
    GLint m1 = glGetUniformLocation((GLuint)prog, "uTexMode1");
    if (l0 >= 0) glUniform1i(l0, 1);
    if (l1 >= 0) glUniform1i(l1, 1);
    if (m0 >= 0) glUniform1i(m0, 2);   /* REPLACE */
    if (m1 >= 0) glUniform1i(m1, 2);   /* REPLACE */
  }
}

/* Before every draw: apply the force switches, trace the state, trace the
 * vertex attribute setup.  No-op unless the diagnostic is on. */
static void fb_before_draw(unsigned mode, int count, int indexed) {
  (void)indexed;
  if (!g_fb_sw.resolved) return;
  if (!g_fb_sw.enabled) return;
  if (g_fb_sw.noblend) glDisable(GL_BLEND);
  if (g_fb_sw.noscissor) glDisable(GL_SCISSOR_TEST);
  if (g_fb_sw.nodepth) glDisable(GL_DEPTH_TEST);
  if (g_fb_sw.magentatex) fb_force_magenta_texture();
  if (!g_fb_armed) return;
  g_fb_draw_no++;
  if (g_fb_detail_lines < 24u) {
    g_fb_detail_lines++;
    fb_draw_state_log(mode, count, g_fb_draw_no);
  }
}

static void fb_after_draw(unsigned mode, int count) {
  if (!g_fb_armed) return;
  fb_bisect_sample("draw", g_fb_draw_no, mode, count);
}

static void fb_after_clear(void) {
  if (!g_fb_armed) return;
  g_fb_have_last = 0;
  fb_bisect_sample("clear", 0, 0, 0);
}

/* glVertexAttribPointer traffic on a captured frame: stride/offset are the
 * "geometry collapse" suspects the lead's list asks for. */
static void fb_note_attrib(unsigned index, int size, unsigned type, int stride,
                           const void *ptr) {
  char line[240];
  char *p;
  if (!g_fb_armed || g_fb_detail_lines >= 40u) return;
  g_fb_attrib_no++;
  g_fb_detail_lines++;
  p = line;
  p = fb_str(p, "fb-attrib #");
  p = fb_dec(p, g_fb_attrib_no);
  p = fb_str(p, " idx=");
  p = fb_dec(p, index);
  p = fb_str(p, " size=");
  p = fb_dec(p, (unsigned)(size < 0 ? 0 : size));
  p = fb_str(p, " type=");
  p = fb_dec(p, type);
  p = fb_str(p, " stride=");
  p = fb_dec(p, (unsigned)(stride < 0 ? 0 : stride));
  p = fb_str(p, " off=");
  p = fb_hex(p, (unsigned)(uintptr_t)ptr & 0xFFFFFFFFu, 8);
  *p = 0;
  glc_logf("%s", line);
}

/* ---------------------------------------------------------------------- */
/* GL-level texture upload trace                                          */
/* ---------------------------------------------------------------------- */
/* The layer trace (gl_texture.c, `texdiag:`) says what the engine sent and by
 * which route it was handled.  This one says what GLES actually received, with
 * the GL error and the logical object at the active unit, so a rejected or
 * ignored upload cannot hide.  Same rate limit: first 30, then every 100th,
 * plus every one that raised a GL error. */
static unsigned g_fb_gltex_events;

/* Byte count to hash for one GL upload.  `fmt`/`type` are the pair handed to
 * GLES, so this is the real size of the buffer we may read: the layer converts
 * most uploads to RGBA8 and passes a few pairs natively (5_6_5 etc.). */
static unsigned fb_gltex_bytes(unsigned fmt, unsigned type, int w, int h) {
  unsigned c, t;
  if (w <= 0 || h <= 0) return 0;
  switch (fmt) {
    case 0x1907u:                        /* GL_RGB   */
    case 0x80E0u: c = 3u; break;         /* GL_BGR   */
    case 0x1909u:                        /* GL_LUMINANCE */
    case 0x1906u:                        /* GL_ALPHA     */
    case 0x1903u: c = 1u; break;         /* GL_RED       */
    case 0x190Au:                        /* GL_LUMINANCE_ALPHA */
    case 0x8227u: c = 2u; break;         /* GL_RG             */
    default: c = 4u; break;              /* RGBA / BGRA / decoded DXT */
  }
  t = 1u;
  if (type == 0x8363u || type == 0x8033u || type == 0x8034u) t = 2u;
  return (unsigned)w * (unsigned)h * c * t;
}

static void fb_gltex_log(int kind, unsigned target, int level, int internal,
                         int w, int h, int x, int y, unsigned fmt, unsigned type,
                         const void *pixels, int err, int pre_err) {
  unsigned hash = 0, distinct = 0, bytes = 0, win = 0;
  uint32_t unit = (uint32_t)glc_st.active_unit;
  uint32_t id;
  char line[300];
  char *p;

  if (unit >= GLC_MAX_TEXTURE_UNITS) unit = 0;
  id = glc_st.a.bound_tex[unit];
  if (kind != 2 && pixels) {
    bytes = fb_gltex_bytes(fmt, type, w, h);     /* the size GL derives */
    win = bytes > (256u * 1024u) ? (256u * 1024u) : bytes;
    if (win) {
      const uint8_t *q = (const uint8_t *)pixels;
      unsigned i, i2, cnt = 0;
      uint8_t bits[32];
      memset(bits, 0, sizeof bits);
      hash = 2166136261u;
      for (i = 0; i < win; i++) {
        hash = (hash ^ (uint32_t)q[i]) * 16777619u;
        bits[q[i] >> 3] |= (uint8_t)(1u << (q[i] & 7u));
      }
      for (i2 = 0; i2 < 256u; i2++)
        if (bits[i2 >> 3] & (uint8_t)(1u << (i2 & 7u))) cnt++;
      distinct = cnt;
    }
  }
  p = line;
  p = fb_str(p, "gltex #");
  p = fb_dec(p, g_fb_gltex_events);
  p = fb_str(p, kind == 0 ? " image" : (kind == 1 ? " sub" : " copy"));
  p = fb_str(p, " id=");
  p = fb_dec(p, id);
  p = fb_str(p, " unit=");
  p = fb_dec(p, unit);
  p = fb_str(p, " target=0x");
  p = fb_hex(p, target, 4);
  p = fb_str(p, " level=");
  p = fb_dec(p, (unsigned)(level < 0 ? 0 : level));
  p = fb_str(p, " ifmt=0x");
  p = fb_hex(p, (unsigned)internal, 4);
  if (kind != 2) {
    p = fb_str(p, " fmt=0x");
    p = fb_hex(p, fmt, 4);
    p = fb_str(p, " type=0x");
    p = fb_hex(p, type, 4);
  }
  if (kind == 1) {
    p = fb_str(p, " at=");
    p = fb_dec(p, (unsigned)(x < 0 ? 0 : x));
    *p++ = ',';
    p = fb_dec(p, (unsigned)(y < 0 ? 0 : y));
  }
  p = fb_str(p, " ");
  p = fb_dec(p, (unsigned)(w < 0 ? 0 : w));
  *p++ = 'x';
  p = fb_dec(p, (unsigned)(h < 0 ? 0 : h));
  if (kind != 2) {
    p = fb_str(p, " bytes=");
    p = fb_dec(p, bytes);
    if (win < bytes) {
      p = fb_str(p, " hashed=");
      p = fb_dec(p, win);
    }
    p = fb_str(p, " fnv=");
    p = fb_hex(p, hash, 8);
    p = fb_str(p, " distinct=");
    p = fb_dec(p, distinct);
  }
  if (pre_err) {
    p = fb_str(p, " pre=0x");
    p = fb_hex(p, (unsigned)pre_err & 0xFFu, 1);
  }
  p = fb_str(p, " err=0x");
  p = fb_hex(p, (unsigned)err & 0xFFu, 1);
  *p = 0;
  glc_logf("%s", line);
}

/* ---------------------------------------------------------------------- */
/* Present schedule                                                       */
/* ---------------------------------------------------------------------- */
static int fb_is_capture_present(unsigned n) {
  return n == 60u || n == 120u || n == 180u ||
         (n >= 300u && (n % 300u) == 0u);
}

/* Called from gles_swap_buffers(): phase 0 before eglSwapBuffers(), phase 1
 * right after it.  Everything expensive lives behind the schedule. */
static void fb_present_tick(int after_swap) {
  unsigned draws_now = glc_c_draw_elems + glc_c_draw_arrays;

  if (after_swap) {
    fb_capture_post();
    return;
  }
  g_fb_presents++;
  fb_resolve();
  if (!g_fb_sw.enabled) {
    g_fb_draws_prev = draws_now;
    g_fb_armed = 0;
    return;
  }
  if (g_fb_presents <= 5u || (g_fb_presents % 300u) == 0u)
    fb_state_log(g_fb_presents, draws_now - g_fb_draws_prev);
  g_fb_draws_prev = draws_now;

  if (fb_is_capture_present(g_fb_presents) && g_fb_captures < FB_CAP_MAX) {
    g_fb_captures++;
    fb_capture_pre(g_fb_presents);
  }
  g_fb_armed = 0;     /* the frame that just ended; re-arm for the next one */
  if (g_fb_captures < FB_CAP_MAX &&
      fb_is_capture_present(g_fb_presents + 1u)) {
    g_fb_armed = 1;
    g_fb_draw_no = 0;
    g_fb_attrib_no = 0;
    g_fb_detail_lines = 0;
    g_fb_have_last = 0;
  }
}

static int gles_is_current(void) {
  return eglGetCurrentContext() != EGL_NO_CONTEXT;
}

static void gles_swap_buffers(void) {
  EGLDisplay dpy = eglGetCurrentDisplay();
  EGLSurface surf = eglGetCurrentSurface(EGL_DRAW);
  glc_c_present++;
  if (dpy != EGL_NO_DISPLAY && surf != EGL_NO_SURFACE) {
    /* Read the back buffer before the swap: after eglSwapBuffers() EGL leaves
     * its content undefined, which is exactly what the retry path measures. */
    fb_present_tick(0);
    eglSwapBuffers(dpy, surf);
    fb_present_tick(1);
  }
#if defined(__ANDROID__)
  /* Re-bind the current surface/context on the game thread for the next frame.
   * After a pause/resume the UI thread destroyed the old EGL surface and made
   * a new one; this thread still holds the dead pair, so the draws above went
   * nowhere and the screen stays black while the engine keeps running.  See
   * gles_ensure_current() in port/android/jni/render_gles.c. */
  { extern int gles_ensure_current(void); gles_ensure_current(); }
#endif
}

/* Every wrapper below is the plain-C twin of an ES3 entry point.  The GLenum /
 * GLint / GLsizei family are 32-bit typedefs, so the vtable signature matches
 * the GL one exactly. */
static void gles_enable(unsigned cap) { glc_c_enable++; glEnable(cap); }
static void gles_disable(unsigned cap) { glDisable(cap); }
static void gles_blend_func(unsigned s, unsigned d) { glBlendFunc(s, d); }
static void gles_blend_equation(unsigned e) { glBlendEquation(e); }
static void gles_depth_func(unsigned f) { glDepthFunc(f); }
static void gles_depth_mask(int flag) { glDepthMask(flag ? GL_TRUE : GL_FALSE); }
static void gles_depth_range(float n, float f) { glDepthRangef(n, f); }
static void gles_cull_face(unsigned m) { glCullFace(m); }
static void gles_front_face(unsigned m) { glFrontFace(m); }
static void gles_color_mask(int r, int g, int b, int a) {
  glColorMask(r ? GL_TRUE : GL_FALSE, g ? GL_TRUE : GL_FALSE,
              b ? GL_TRUE : GL_FALSE, a ? GL_TRUE : GL_FALSE);
}
/* Engine viewport / scissor are in the engine's client space (1280x720); the
 * window-size shim maps them into the EGL surface (aspect-preserving, centred
 * letterbox).  Identity when no surface size was reported (host). */
static void gles_scissor(int x, int y, int w, int h) {
  extern int win32_map_client_rect(int, int, int, int, int *, int *, int *, int *);
  int ox, oy, ow, oh;
  win32_map_client_rect(x, y, w, h, &ox, &oy, &ow, &oh);
  glScissor(ox, oy, ow < 0 ? 0 : ow, oh < 0 ? 0 : oh);
}
static void gles_viewport(int x, int y, int w, int h) {
  extern int win32_map_client_rect(int, int, int, int, int *, int *, int *, int *);
  int ox, oy, ow, oh;
  win32_map_client_rect(x, y, w, h, &ox, &oy, &ow, &oh);
  if (ow < 1) ow = 1;
  if (oh < 1) oh = 1;
  glViewport(ox, oy, ow, oh);
}
static void gles_clear_color(float r, float g, float b, float a) {
  glClearColor(r, g, b, a);
}
static void gles_clear_depth(float d) { glClearDepthf(d); }
static void gles_clear_stencil(int s) { glClearStencil(s); }
static void gles_clear(unsigned mask) {
  glc_c_clear++;
  glClear(mask);
  fb_after_clear();
}
static void gles_line_width(float w) { glLineWidth(w); }
static void gles_stencil_mask(unsigned m) { glStencilMask(m); }
static void gles_stencil_func(unsigned f, int ref, unsigned mask) {
  glStencilFunc(f, ref, mask);
}
static void gles_stencil_op(unsigned a, unsigned b, unsigned c) {
  glStencilOp(a, b, c);
}
static void gles_gen_buffers(int n, uint32_t *ids) { glGenBuffers(n, ids); }
static void gles_delete_buffers(int n, const uint32_t *ids) {
  glDeleteBuffers(n, ids);
}
static void gles_bind_buffer(unsigned t, uint32_t id) { glBindBuffer(t, id); }
static void gles_buffer_data(unsigned t, size_t size, const void *p,
                             unsigned usage) {
  glc_c_buf_data++; glc_b_buf_data += (unsigned long long)size;
  glBufferData(t, (GLsizeiptr)size, p, usage);
}
static void gles_buffer_sub_data(unsigned t, size_t off, size_t size,
                                 const void *p) {
  glBufferSubData(t, (GLintptr)off, (GLsizeiptr)size, p);
}
static void gles_draw_arrays(unsigned mode, int first, int count) {
  glc_c_draw_arrays++;
  fb_before_draw(mode, count, 0);
  glDrawArrays(mode, first, count);
  fb_after_draw(mode, count);
}
static void gles_draw_elements(unsigned mode, int count, unsigned type,
                               const void *idx) {
  glc_c_draw_elems++;
  fb_before_draw(mode, count, 1);
  glDrawElements(mode, count, type, idx);
  fb_after_draw(mode, count);
}
static void gles_gen_textures(int n, uint32_t *ids) { glGenTextures(n, ids); }
static void gles_delete_textures(int n, const uint32_t *ids) {
  glDeleteTextures(n, ids);
}
static void gles_bind_texture(unsigned t, uint32_t id) { glBindTexture(t, id); }
/* The layer's vtable addresses texture units by index (0, 1, ...); GL wants
 * GL_TEXTURE0 + index.  Forwarding the index unchanged was a real bug: the call
 * raised GL_INVALID_ENUM, the active unit never changed, every bind stayed on
 * TEXTURE0 and glc_shader_bind_textures() finished by leaving the 1x1 white
 * dummy texture bound on unit 0 - the uniform grey GUI quads. */
static void gles_active_texture(unsigned unit) {
  if (unit >= 32u) unit = 0;            /* defensive: an enum where an index is */
  glActiveTexture((GLenum)(GL_TEXTURE0 + unit));
}
static void gles_tex_image2d(unsigned target, int level, int internal, int w,
                             int h, int border, unsigned fmt, unsigned type,
                             const void *pixels) {
  int err, pre;
  glc_c_tex_image++; glc_b_tex_image += (unsigned long long)w * (unsigned long long)h * 4u;
  pre = (int)glGetError();          /* drain: anything already queued is not ours */
  glTexImage2D(target, level, internal, w, h, border, fmt, type, pixels);
  err = (int)glGetError();
  if (err != 0 || pre != 0 || g_fb_gltex_events < 30u ||
      (g_fb_gltex_events % 100u) == 0u)
    fb_gltex_log(0, target, level, internal, w, h, 0, 0, fmt, type, pixels, err,
                 pre);
  g_fb_gltex_events++;
}
static void gles_tex_sub_image2d(unsigned target, int level, int x, int y, int w,
                                 int h, unsigned fmt, unsigned type,
                                 const void *pixels) {
  int err, pre;
  glc_c_tex_sub++; glc_b_tex_sub += (unsigned long long)w * (unsigned long long)h * 4u;
  pre = (int)glGetError();
  glTexSubImage2D(target, level, x, y, w, h, fmt, type, pixels);
  err = (int)glGetError();
  if (err != 0 || pre != 0 || g_fb_gltex_events < 30u ||
      (g_fb_gltex_events % 100u) == 0u)
    fb_gltex_log(1, target, level, 0, w, h, x, y, fmt, type, pixels, err, pre);
  g_fb_gltex_events++;
}
static void gles_tex_parameteri(unsigned t, unsigned p, int v) {
  glTexParameteri(t, p, v);
}
static void gles_generate_mipmap(unsigned t) { glGenerateMipmap(t); }
static void gles_pixel_storei(unsigned p, int v) { glPixelStorei(p, v); }
static void gles_copy_tex_image2d(unsigned t, int level, int internal, int x,
                                  int y, int w, int h, int border) {
  int err, pre;
  pre = (int)glGetError();
  glCopyTexImage2D(t, level, internal, x, y, w, h, border);
  err = (int)glGetError();
  if (err != 0 || pre != 0 || g_fb_gltex_events < 30u ||
      (g_fb_gltex_events % 100u) == 0u)
    fb_gltex_log(2, t, level, internal, w, h, x, y, 0u, 0u, NULL, err, pre);
  g_fb_gltex_events++;
}
static void gles_copy_tex_sub_image2d(unsigned t, int level, int xo, int yo,
                                     int x, int y, int w, int h) {
  glCopyTexSubImage2D(t, level, xo, yo, x, y, w, h);
}
static void gles_read_pixels(int x, int y, int w, int h, unsigned fmt,
                             unsigned type, void *p) {
  glReadPixels(x, y, w, h, fmt, type, p);
}
static uint32_t gles_create_shader(unsigned type) { return glCreateShader(type); }
static void gles_shader_source(uint32_t s, const char *src) {
  glShaderSource(s, 1, &src, NULL);
}
static void gles_compile_shader(uint32_t s) { glCompileShader(s); }
static int gles_get_shader_iv(uint32_t s, unsigned p) {
  GLint v = 0;
  glGetShaderiv(s, p, &v);
  return (int)v;
}
static void gles_get_shader_log(uint32_t s, char *out, int cap) {
  GLsizei n = 0;
  if (cap <= 0) return;
  glGetShaderInfoLog(s, cap - 1, &n, out);
  out[n < cap ? n : cap - 1] = 0;
}
static uint32_t gles_create_program(void) { return glCreateProgram(); }
static void gles_attach_shader(uint32_t p, uint32_t s) { glAttachShader(p, s); }
static void gles_bind_attrib_location(uint32_t p, unsigned i, const char *n) {
  glBindAttribLocation(p, i, n);
}
static void gles_link_program(uint32_t p) { glLinkProgram(p); }
static int gles_get_program_iv(uint32_t p, unsigned pn) {
  GLint v = 0;
  glGetProgramiv(p, pn, &v);
  return (int)v;
}
static void gles_get_program_log(uint32_t p, char *out, int cap) {
  GLsizei n = 0;
  if (cap <= 0) return;
  glGetProgramInfoLog(p, cap - 1, &n, out);
  out[n < cap ? n : cap - 1] = 0;
}
static void gles_use_program(uint32_t p) { glUseProgram(p); }
static void gles_delete_program(uint32_t p) { glDeleteProgram(p); }
static void gles_delete_shader(uint32_t s) { glDeleteShader(s); }
static int gles_get_uniform_location(uint32_t p, const char *n) {
  return glGetUniformLocation(p, n);
}
static void gles_uniform1i(int l, int v) { glUniform1i(l, v); }
static void gles_uniform1f(int l, float v) { glUniform1f(l, v); }
static void gles_uniform2f(int l, float a, float b) { glUniform2f(l, a, b); }
static void gles_uniform3fv(int l, const float *v) { glUniform3fv(l, 1, v); }
static void gles_uniform4fv(int l, const float *v) { glUniform4fv(l, 1, v); }
static void gles_uniform_mat4fv(int l, const float *m) {
  glUniformMatrix4fv(l, 1, GL_FALSE, m);
}
static void gles_uniform_mat3fv(int l, const float *m) {
  glUniformMatrix3fv(l, 1, GL_FALSE, m);
}
static void gles_enable_attrib_array(unsigned i) { glEnableVertexAttribArray(i); }
static void gles_disable_attrib_array(unsigned i) {
  glDisableVertexAttribArray(i);
}
static void gles_vertex_attrib_pointer(unsigned i, int size, unsigned type,
                                       int norm, int stride, const void *p) {
  fb_note_attrib(i, size, type, stride, p);
  glVertexAttribPointer(i, size, type, norm ? GL_TRUE : GL_FALSE, stride, p);
}
static void gles_get_string(unsigned name, char *out, int cap) {
  const GLubyte *s = glGetString(name);
  int i = 0;
  if (!out || cap <= 0) return;
  if (!s) { out[0] = 0; return; }
  while (s[i] && i < cap - 1) { out[i] = (char)s[i]; i++; }
  out[i] = 0;
}
static void gles_finish(void) { glFinish(); }
static void gles_flush(void) { glFlush(); }

static const glc_backend g_gles_backend = {
  "GLES3/EGL",
  gles_is_current,
  gles_swap_buffers,
  gles_finish,
  gles_flush,
  gles_enable,
  gles_disable,
  gles_blend_func,
  gles_blend_equation,
  gles_depth_func,
  gles_depth_mask,
  gles_depth_range,
  gles_cull_face,
  gles_front_face,
  gles_color_mask,
  gles_scissor,
  gles_viewport,
  gles_clear_color,
  gles_clear_depth,
  gles_clear_stencil,
  gles_clear,
  gles_line_width,
  gles_stencil_mask,
  gles_stencil_func,
  gles_stencil_op,
  gles_gen_buffers,
  gles_delete_buffers,
  gles_bind_buffer,
  gles_buffer_data,
  gles_buffer_sub_data,
  gles_draw_arrays,
  gles_draw_elements,
  gles_gen_textures,
  gles_delete_textures,
  gles_bind_texture,
  gles_active_texture,
  gles_tex_image2d,
  gles_tex_sub_image2d,
  gles_tex_parameteri,
  gles_generate_mipmap,
  gles_pixel_storei,
  gles_copy_tex_image2d,
  gles_copy_tex_sub_image2d,
  gles_read_pixels,
  gles_create_shader,
  gles_shader_source,
  gles_compile_shader,
  gles_get_shader_iv,
  gles_get_shader_log,
  gles_create_program,
  gles_attach_shader,
  gles_bind_attrib_location,
  gles_link_program,
  gles_get_program_iv,
  gles_get_program_log,
  gles_use_program,
  gles_delete_program,
  gles_delete_shader,
  gles_get_uniform_location,
  gles_uniform1i,
  gles_uniform1f,
  gles_uniform2f,
  gles_uniform3fv,
  gles_uniform4fv,
  gles_uniform_mat4fv,
  gles_uniform_mat3fv,
  gles_enable_attrib_array,
  gles_disable_attrib_array,
  gles_vertex_attrib_pointer,
  gles_get_string
};

/* Called by the Win32 shim the first time a GL entry point runs, and from a
 * constructor so a plain `dlopen`ed or statically linked port picks it up even
 * if the shim's init path changes. */
void glc_gles_attach(void) { glc_set_backend(&g_gles_backend); }

__attribute__((constructor)) static void gles_ctor(void) {
  glc_set_backend(&g_gles_backend);
}

#else /* !Android: the host test provides its own recording backend. */

#include "gl_compat.h"

void glc_gles_attach(void) { /* nothing to attach off-device */ }

/* The host harness is headless: there is no default framebuffer to read, so the
 * capture switch only records the directory and never produces files. */
void glc_set_capture_dir(const char *dir) { (void)dir; }

#endif
