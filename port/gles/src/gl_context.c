/* gl_context.c -- process-wide plumbing for the GL compatibility layer.
 *
 * Owns: the log sink, the host allocator, the guest-memory binding, the GLES
 * backend pointer and its "is a context current" probe, the context/frame
 * lifecycle, the statistics block, and the headless contract that makes every
 * entry point safe to call with no EGL context.
 *
 * Headless contract (see README.md):
 *   - glc_dev() returns NULL whenever no context is current;
 *   - every caller tests it *once* per operation and records state instead of
 *     issuing GL calls;
 *   - GL object ids handed to the guest are ours (dense integers), never GL
 *     names, so the guest can create/bind/delete textures before the context
 *     exists and everything is replayed on the first real frame.
 */
#include <stdarg.h>

#include "gl_compat.h"

/* ---------------------------------------------------------------------- */
/* Logging                                                                */
/* ---------------------------------------------------------------------- */
static glc_log_fn g_log_fn;
static void *g_log_user;

void glc_set_log(glc_log_fn fn, void *user) {
  g_log_fn = fn;
  g_log_user = user;
}

/* Minimal formatter: %s %c %d %i %u %x %X %p %f with optional width and
 * zero/space pad.  Deliberately small (the freestanding host build has no
 * stdio) but complete enough for every message in this layer. */
static unsigned fmt_uint(char *buf, unsigned cap, unsigned v, unsigned base,
                         int upper, int width, char pad) {
  char tmp[36];
  const char *digits = upper ? "0123456789ABCDEF" : "0123456789abcdef";
  unsigned n = 0, out = 0;
  do {
    tmp[n++] = digits[v % base];
    v /= base;
  } while (v);
  while ((int)n < width && out + n < cap) {
    buf[out++] = pad;
    width--;
  }
  while (n && out < cap) buf[out++] = tmp[--n];
  return out;
}

static unsigned fmt_int(char *buf, unsigned cap, int v, int width, char pad) {
  unsigned out = 0;
  unsigned uv;
  if (v < 0) {
    if (cap) buf[out++] = '-';
    uv = (unsigned)(-v);
    if (width > 0) width--;
    out += fmt_uint(buf + out, cap - out, uv, 10, 0, width, pad);
    return out;
  }
  uv = (unsigned)v;
  return fmt_uint(buf + out, cap - out, uv, 10, 0, width, pad);
}

/* %f with `prec` decimals; no exponent form (all our values are sane). */
static unsigned fmt_float(char *buf, unsigned cap, float f, int prec) {
  unsigned out = 0;
  int neg = 0;
  if (prec < 0) prec = 3;
  if (prec > 6) prec = 6;
  if (f != f) {                     /* NaN */
    const char *s = "nan";
    while (*s && out < cap) buf[out++] = *s++;
    return out;
  }
  if (f > 1e30f) f = 1e30f;
  if (f < -1e30f) f = -1e30f;
  if (f < 0.0f) { neg = 1; f = -f; }
  {
    double scale = 1.0;
    int i;
    for (i = 0; i < prec; i++) scale *= 10.0;
    /* round to the requested precision without libm */
    double scaled = (double)f * scale;
    unsigned long long iv = (unsigned long long)(scaled + 0.5);
    unsigned long long ip = iv / (unsigned long long)scale;
    unsigned long long fp = iv % (unsigned long long)scale;
    if (neg && out < cap) buf[out++] = '-';
    out += fmt_uint(buf + out, cap - out, (unsigned)ip, 10, 0, 1, ' ');
    if (prec) {
      char frac[8];
      int k;
      if (out < cap) buf[out++] = '.';
      for (k = prec - 1; k >= 0; k--) {
        frac[k] = (char)('0' + (int)(fp % 10u));
        fp /= 10u;
      }
      for (k = 0; k < prec && out < cap; k++) buf[out++] = frac[k];
    }
  }
  return out;
}

static unsigned glc_vformat(char *buf, unsigned cap, const char *fmt,
                            va_list ap) {
  unsigned out = 0;
  if (!cap) return 0;
  while (*fmt) {
    if (*fmt != '%') {
      if (out + 1 < cap) buf[out++] = *fmt;
      fmt++;
      continue;
    }
    fmt++;
    if (*fmt == '%') {
      if (out + 1 < cap) buf[out++] = '%';
      fmt++;
      continue;
    }
    {
      char pad = ' ';
      int width = 0, lng = 0;
      if (*fmt == '0') { pad = '0'; fmt++; }
      while (*fmt >= '0' && *fmt <= '9') { width = width * 10 + (*fmt - '0'); fmt++; }
      while (*fmt == 'l' || *fmt == 'h') { lng = (*fmt == 'l') ? 1 : 0; fmt++; }
      (void)lng;
      switch (*fmt) {
        case 's': {
          const char *s = va_arg(ap, const char *);
          if (!s) s = "(null)";
          while (*s && out + 1 < cap) buf[out++] = *s++;
          break;
        }
        case 'c': {
          char c = (char)va_arg(ap, int);
          if (out + 1 < cap) buf[out++] = c;
          break;
        }
        case 'd':
        case 'i':
          out += fmt_int(buf + out, cap - out, va_arg(ap, int), width, pad);
          break;
        case 'u':
          out += fmt_uint(buf + out, cap - out, va_arg(ap, unsigned), 10, 0,
                          width, pad);
          break;
        case 'x':
          out += fmt_uint(buf + out, cap - out, va_arg(ap, unsigned), 16, 0,
                          width, pad);
          break;
        case 'X':
          out += fmt_uint(buf + out, cap - out, va_arg(ap, unsigned), 16, 1,
                          width, pad);
          break;
        case 'p':
          if (out + 1 < cap) buf[out++] = '0';
          if (out + 1 < cap) buf[out++] = 'x';
          out += fmt_uint(buf + out, cap - out,
                          (unsigned)(uintptr_t)va_arg(ap, void *), 16, 0,
                          width, '0');
          break;
        case 'f':
          out += fmt_float(buf + out, cap - out, (float)va_arg(ap, double),
                           width ? width : 3);
          break;
        default:
          if (out + 1 < cap) buf[out++] = '%';
          if (out + 1 < cap) buf[out++] = *fmt;
          break;
      }
    }
    if (*fmt) fmt++;
  }
  buf[out < cap ? out : cap - 1] = 0;
  return out;
}

void glc_logf(const char *fmt, ...) {
  char buf[320];
  va_list ap;
  if (!g_log_fn) return;
  va_start(ap, fmt);
  glc_vformat(buf, sizeof buf, fmt, ap);
  va_end(ap);
  g_log_fn(g_log_user, buf);
}

int glc_warn_once(int *flag, const char *fmt, ...) {
  char buf[320];
  va_list ap;
  if (!flag || *flag) return 0;
  *flag = 1;
  if (!g_log_fn) return 1;
  va_start(ap, fmt);
  glc_vformat(buf, sizeof buf, fmt, ap);
  va_end(ap);
  g_log_fn(g_log_user, buf);
  return 1;
}

/* ---------------------------------------------------------------------- */
/* Allocator                                                              */
/* ---------------------------------------------------------------------- */
/* Copy the payload of a malloc-family function so the layer never needs a
 * declaration it cannot get (the freestanding host test supplies hooks). */
extern void *malloc(size_t);
extern void free(void *);
extern void *realloc(void *, size_t);

static void *default_alloc(size_t n) { return malloc(n); }
static void  default_free(void *p) { free(p); }
static void *default_realloc(void *p, size_t n) { return realloc(p, n); }

static glc_allocator g_alloc = {default_alloc, default_free, default_realloc};

void glc_set_allocator(const glc_allocator *a) {
  if (a && a->alloc && a->free && a->realloc) {
    g_alloc = *a;
  } else {
    g_alloc.alloc = default_alloc;
    g_alloc.free = default_free;
    g_alloc.realloc = default_realloc;
  }
}

void *glc_alloc(size_t n) { return g_alloc.alloc(n); }
void  glc_free(void *p) { if (p) g_alloc.free(p); }
void *glc_realloc(void *p, size_t n) { return g_alloc.realloc(p, n); }

/* ---------------------------------------------------------------------- */
/* Guest memory                                                           */
/* ---------------------------------------------------------------------- */
static const uint8_t *g_guest_mem;
static uint32_t g_guest_size;

void glc_set_guest_memory(const uint8_t *base, uint32_t size) {
  g_guest_mem = base;
  g_guest_size = base ? size : 0;
}

uint32_t glc_guest_size(void) { return g_guest_size; }

const uint8_t *glc_guest_ptr(uint32_t addr, uint32_t bytes) {
  if (!g_guest_mem) return NULL;
  if (addr > g_guest_size) return NULL;
  if (bytes > g_guest_size - addr) return NULL;
  return g_guest_mem + addr;
}

/* ---------------------------------------------------------------------- */
/* Backend                                                                */
/* ---------------------------------------------------------------------- */
static const glc_backend *g_backend;
static int g_dev_valid;          /* cached answer of is_current()          */
static int g_dev_present;        /* cached "we may issue GL calls"         */
static int g_context_active;     /* guest-side wglMakeCurrent state        */
static int g_ever_had_context;
/* Bumped by glc_context_activate() so a re-created context is detected. */
static unsigned g_context_generation;
static unsigned g_seen_generation;
static int g_warn_headless;

void glc_set_backend(const glc_backend *backend) {
  g_backend = backend;
  g_dev_valid = 0;
  g_dev_present = 0;
  if (backend && backend->is_current && backend->is_current()) {
    g_dev_present = 1;
    g_dev_valid = 1;
    g_ever_had_context = 1;
  }
}

void glc_invalidate_device(void) {
  int was = g_dev_present;
  g_dev_valid = 0;
  g_dev_present = 0;
  (void)was;
}

int glc_device_available(void) {
  if (!g_backend) return 0;
  if (!g_dev_valid) {
    g_dev_present = (g_backend->is_current && g_backend->is_current()) ? 1 : 0;
    g_dev_valid = 1;
    if (g_dev_present) {
      if (!g_ever_had_context) {
        g_ever_had_context = 1;
        glc_logf("gles: GLES context became current (%s)", g_backend->name);
        /* Objects created headless must be materialised now. */
        glc_texture_sync();
        glc_shader_ensure_ready();
        glc_apply_state();
      } else if (g_context_generation != g_seen_generation) {
        /* A *different* context: every GL name we hold belongs to the old one. */
        g_seen_generation = g_context_generation;
        glc_logf("gles: new GLES context: re-creating GL objects");
        glc_texture_forget_gl_names();
        glc_immediate_forget_gl_objects();
        glc_state_forget_applied();
        glc_shader_shutdown();
        glc_shader_ensure_ready();
        glc_texture_sync();
        glc_apply_state();
      }
    }
  }
  return g_dev_present;
}

const glc_backend *glc_dev(void) {
  return glc_device_available() ? g_backend : NULL;
}

/* ---------------------------------------------------------------------- */
/* Lifecycle / frames                                                     */
/* ---------------------------------------------------------------------- */
static glc_stats g_stats;
static int g_width = 1280, g_height = 720;
static int g_initialised;
static void *g_native_window;

const glc_stats *glc_get_stats(void) { return &g_stats; }
void glc_reset_stats(void) {
  uint8_t *p = (uint8_t *)&g_stats;
  unsigned i;
  for (i = 0; i < sizeof g_stats; i++) p[i] = 0;
}

int glc_init(void) {
  if (g_initialised) return 0;
  glc_state_reset();
  glc_texture_reset();
  glc_display_list_reset();
  glc_reset_stats();
  g_initialised = 1;
  return 0;
}

void glc_shutdown(void) {
  if (!g_initialised) return;
  if (glc_device_available()) {
    /* Flush what can still be drawn, then let go of our GL objects. */
    glc_flush_batch();
    glc_shader_shutdown();
  }
  glc_texture_reset();
  glc_display_list_reset();
  g_initialised = 0;
  g_dev_valid = 0;
  g_dev_present = 0;
  g_context_active = 0;
}

void glc_context_activate(int on) {
  if (!!on == !!g_context_active) return;
  g_context_active = on ? 1 : 0;
  if (on) g_context_generation++;
  glc_invalidate_device();
  if (on) {
    if (glc_device_available()) {
      /* A brand-new context: our GL names are stale, rebuild everything. */
      glc_texture_sync();
      glc_shader_ensure_ready();
      glc_apply_state();
    } else {
      glc_warn_once(&g_warn_headless,
                    "gles: wglMakeCurrent with no EGL surface: running headless");
    }
  }
}

int glc_context_is_active(void) { return g_context_active; }

void glc_set_surface_size(int width, int height) {
  if (width > 0) g_width = width;
  if (height > 0) g_height = height;
}

void glc_get_surface_size(int *width, int *height) {
  if (width) *width = g_width;
  if (height) *height = g_height;
}

void glc_set_native_window(void *native_window) {
  g_native_window = native_window;
  glc_invalidate_device();
}

void *glc_get_native_window(void) { return g_native_window; }

void glc_begin_frame(int width, int height) {
  glc_init();
  if (width > 0) g_width = width;
  if (height > 0) g_height = height;
  g_stats.frames++;
  glc_shader_ensure_ready();
}

void glc_end_frame(void) {
  glc_flush_batch();
  glc_present();
}

void glc_present(void) {
  const glc_backend *d = glc_dev();
  if (!d) return;
  glc_flush_batch();
  if (d->swap_buffers) d->swap_buffers();
}

/* ---------------------------------------------------------------------- */
/* Statistics helpers used by the other translation units                  */
/* ---------------------------------------------------------------------- */
void glc_stat_draw(int vertices) {
  g_stats.draw_calls++;
  g_stats.vertices += (uint64_t)(vertices < 0 ? 0 : vertices);
}
void glc_stat_batch(void) { g_stats.batches++; }
void glc_stat_upload(void) { g_stats.textures_uploaded++; }
void glc_stat_decompress(uint32_t bytes) {
  g_stats.textures_decompressed++;
  g_stats.dxt_bytes_decoded += bytes;
}
void glc_stat_state(void) { g_stats.state_changes++; }
void glc_stat_list_call(void) { g_stats.display_list_calls++; }
void glc_stat_unsupported(void) { g_stats.unsupported++; }
