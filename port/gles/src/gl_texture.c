/* gl_texture.c -- texture objects, format conversion, S3TC decoding and the
 * game's .xtc texture bank.
 *
 * Why this is not a thin wrapper over glTexImage2D
 * -----------------------------------------------
 * The renderer ships DXT1/DXT5 textures and GLES 3.0 has no S3TC.  The
 * plug-in uploads them through *glTexImage2D* with a compressed internal
 * format (its own log line reads "glTexImage2D S3TC %dx%d"), relying on
 * GL_EXT_texture_compression_s3tc which explicitly allows that; so every
 * compressed upload is decompressed here on the CPU into RGBA8 and handed to
 * GLES as GL_RGBA8.  glc_dxt_decode_cached() keeps a small direct-mapped cache
 * so the same block is never decoded twice (level re-uploads, headless-then-
 * real context, reloads).
 *
 * Texture names are OURS, not GL's: the guest may create/bind/upload textures
 * before any EGL context exists, and the real GL name is minted lazily the
 * first time the object is used with a live context.  Levels uploaded while
 * headless are kept in host memory (bounded by GLC_PENDING_BUDGET) and pushed
 * to GLES by glc_texture_sync() the moment a context appears.
 */
#include "gl_compat.h"

#define GLC_TEX_MAX_LEVELS 16
#define GLC_PENDING_BUDGET (64u * 1024u * 1024u)   /* headless upload cache */
#define GLC_DXT_CACHE_ENTRIES 16
#define GLC_DXT_CACHE_MAX_BYTES (8u * 1024u * 1024u)

typedef struct glc_tex_level {
  int      defined;
  int      width, height;
  uint32_t internal_format;
  uint32_t format;
  int      compressed;          /* source was DXT                      */
  uint8_t *rgba;                /* CPU copy, valid when `pending`      */
  int      pending;             /* uploaded headless, needs a GL upload */
} glc_tex_level;

typedef struct glc_texture {
  int      used;
  uint32_t id;
  uint32_t gl_name;
  int      gl_valid;
  uint32_t target;
  int      base_width, base_height;
  int      levels;
  glc_tex_level lvl[GLC_TEX_MAX_LEVELS];
  int      min_filter, mag_filter, wrap_s, wrap_t;
  int      base_level, max_level;
  int      generate_mipmap;
  int      dirty;
  int      has_base;
} glc_texture;

static glc_texture *g_tex[GLC_MAX_TEXTURES];
static uint32_t g_next_id = 1;
static uint32_t g_pending_bytes;
static int g_warn_pending, g_warn_unknown_id, g_warn_params, g_warn_pow2;
static int g_warn_copy, g_warn_fmt;

/* ---------------------------------------------------------------------- */
/* Small helpers                                                          */
/* ---------------------------------------------------------------------- */
static glc_texture *tex_of(uint32_t id) {
  if (id == 0 || id > GLC_MAX_TEXTURES) return NULL;
  return g_tex[id - 1];
}

static void tex_defaults(glc_texture *t) {
  t->min_filter = GL_NEAREST_MIPMAP_LINEAR;
  t->mag_filter = GL_LINEAR;
  t->wrap_s = GL_REPEAT;
  t->wrap_t = GL_REPEAT;
  t->base_level = 0;
  t->max_level = 1000;
}

/* SREC_GUI_FIX (default ON: the retireal GL 1.1 bind-creates rule is what the
 * engine's 2D GUI texture cache assumes; set SREC_GUI_FIX=0 on the host to
 * A/B against the old behaviour).  Implement
 * the GL 1.1 rule that binding a name which is not currently a texture object
 * *creates* that object (glBindTexture with a name freed by glDeleteTextures
 * is legal GL and is how the engine's 2D GUI texture cache rebuilds a font/UI
 * texture in place; see docs/evidence/gui_textures.md).  Without it the
 * bind is dropped, the following glTexImage2D lands in whatever object was
 * bound before, and every glyph/UI quad samples the wrong texture. */
int srec_gui_fix = 1;

/* Allocate the texture object for one name.  Returns NULL when the name is out
 * of range or already taken. */
static glc_texture *tex_create_id(uint32_t id) {
  glc_texture *t;
  if (id == 0 || id > GLC_MAX_TEXTURES || tex_of(id)) return NULL;
  t = (glc_texture *)glc_alloc(sizeof(glc_texture));
  if (!t) return NULL;
  memset(t, 0, sizeof *t);
  t->used = 1;
  t->id = id;
  t->target = GL_TEXTURE_2D;
  tex_defaults(t);
  g_tex[id - 1] = t;
  return t;
}

static int level_index(int level) {
  return (level < 0 || level >= GLC_TEX_MAX_LEVELS) ? -1 : level;
}

/* ---------------------------------------------------------------------- */
/* Upload / bind trace (docs/evidence/fb_capture.md, "texture side")      */
/* ---------------------------------------------------------------------- */
/* Device evidence: each GUI quad is filled with one constant colour, which is
 * exactly what sampling the 1x1 white dummy texture (glc_dummy_texture) looks
 * like.  These two traces answer the two halves of that question:
 *
 *   - does the engine's texture data ever reach GLES with real bytes, and by
 *     which route (DXT decoded here, converted here, handed to GLES natively,
 *     or dropped),
 *   - which texture object does each draw actually sample (glc_bind_texture),
 *     together with the per-draw bound names in the GLES backend.
 *
 * `fnv` is FNV-1a over (at most) the first 256 KiB of the source, `distinct`
 * the number of distinct byte values in the same window: a real font atlas or
 * menu bitmap has many, a flat/uninitialised block has one or two.
 * Rate limit: the first 30 events and every 100th afterwards. */
static unsigned g_diag_uploads, g_diag_binds, g_diag_convs;
static int g_diag_uploaded;                 /* the last upload reached GLES  */
static const char *g_diag_route = "?";      /* how the last upload was handled */

static int diag_due(unsigned n) { return n < 30u || (n % 100u) == 0u; }

static void diag_bytes(const uint8_t *p, uint32_t n, uint32_t *hash,
                       uint32_t *distinct) {
  uint32_t h = 2166136261u, i, cap;
  uint8_t bits[32];
  if (hash) *hash = 0;
  if (distinct) *distinct = 0;
  if (!p || !n) return;
  cap = n > (256u * 1024u) ? (256u * 1024u) : n;
  memset(bits, 0, sizeof bits);
  for (i = 0; i < cap; i++) {
    h = (h ^ (uint32_t)p[i]) * 16777619u;
    bits[p[i] >> 3] |= (uint8_t)(1u << (p[i] & 7u));
  }
  if (hash) *hash = h;
  if (distinct) {
    uint32_t cnt = 0;
    for (i = 0; i < 256u; i++)
      if (bits[i >> 3] & (uint8_t)(1u << (i & 7u))) cnt++;
    *distinct = cnt;
  }
}

/* ---------------------------------------------------------------------- */
/* S3TC / DXT decoding                                                    */
/* ---------------------------------------------------------------------- */
static void rgb565(unsigned c, int *r, int *g, int *b) {
  int r5 = (int)((c >> 11) & 0x1F);
  int g6 = (int)((c >> 5) & 0x3F);
  int b5 = (int)(c & 0x1F);
  *r = (r5 << 3) | (r5 >> 2);
  *g = (g6 << 2) | (g6 >> 4);
  *b = (b5 << 3) | (b5 >> 2);
}

static uint64_t load48(const uint8_t *p) {
  uint64_t v = 0;
  int i;
  for (i = 5; i >= 0; i--) v = (v << 8) | p[i];
  return v;
}

/* Decode one 4x4 DXT block into `out` (stride = out_stride bytes). */
static void dxt_block(uint32_t fmt, const uint8_t *src, uint8_t *out,
                      int out_stride) {
  int r0, g0, b0, r1, g1, b1;
  int x, y, i;
  int is_dxt1 = (fmt == GL_COMPRESSED_RGB_S3TC_DXT1_EXT ||
                 fmt == GL_COMPRESSED_RGBA_S3TC_DXT1_EXT);
  int has_alpha_block = (fmt == GL_COMPRESSED_RGBA_S3TC_DXT3_EXT ||
                         fmt == GL_COMPRESSED_RGBA_S3TC_DXT5_EXT);
  const uint8_t *color_src = src;
  uint8_t alpha[16];
  int have_alpha = 0;

  if (has_alpha_block) {
    color_src = src + 8;
    if (fmt == GL_COMPRESSED_RGBA_S3TC_DXT3_EXT) {
      /* explicit 4-bit alphas */
      for (i = 0; i < 16; i++) {
        unsigned nib = src[i >> 1];
        int a4 = (i & 1) ? (int)(nib >> 4) : (int)(nib & 0xF);
        alpha[i] = (uint8_t)(a4 * 17);
      }
      have_alpha = 1;
    } else {
      /* DXT5: two alphas + 3-bit indices */
      int a0 = src[0], a1 = src[1];
      uint64_t bits = load48(src + 2);
      int table[8];
      table[0] = a0;
      table[1] = a1;
      if (a0 > a1) {
        for (i = 1; i <= 6; i++)
          table[i + 1] = ((7 - i) * a0 + i * a1) / 7;
      } else {
        for (i = 1; i <= 4; i++)
          table[i + 1] = ((5 - i) * a0 + i * a1) / 5;
        table[6] = 0;
        table[7] = 255;
      }
      for (i = 0; i < 16; i++) alpha[i] = (uint8_t)table[(bits >> (3 * i)) & 7];
      have_alpha = 1;
    }
  }

  {
    unsigned c0 = (unsigned)color_src[0] | ((unsigned)color_src[1] << 8);
    unsigned c1 = (unsigned)color_src[2] | ((unsigned)color_src[3] << 8);
    uint32_t bits = (uint32_t)color_src[4] | ((uint32_t)color_src[5] << 8) |
                    ((uint32_t)color_src[6] << 16) |
                    ((uint32_t)color_src[7] << 24);
    int pal[4][4];
    rgb565(c0, &r0, &g0, &b0);
    rgb565(c1, &r1, &g1, &b1);
    pal[0][0] = r0; pal[0][1] = g0; pal[0][2] = b0; pal[0][3] = 255;
    pal[1][0] = r1; pal[1][1] = g1; pal[1][2] = b1; pal[1][3] = 255;
    if (is_dxt1 && c0 <= c1) {
      /* 1-bit alpha variant */
      pal[2][0] = (r0 + r1) / 2;
      pal[2][1] = (g0 + g1) / 2;
      pal[2][2] = (b0 + b1) / 2;
      pal[2][3] = 255;
      pal[3][0] = pal[3][1] = pal[3][2] = 0;
      pal[3][3] = 0;
    } else {
      pal[2][0] = (2 * r0 + r1) / 3;
      pal[2][1] = (2 * g0 + g1) / 3;
      pal[2][2] = (2 * b0 + b1) / 3;
      pal[2][3] = 255;
      pal[3][0] = (r0 + 2 * r1) / 3;
      pal[3][1] = (g0 + 2 * g1) / 3;
      pal[3][2] = (b0 + 2 * b1) / 3;
      pal[3][3] = 255;
    }
    for (y = 0; y < 4; y++) {
      for (x = 0; x < 4; x++) {
        int idx = (int)((bits >> (2 * (y * 4 + x))) & 3u);
        uint8_t *o = out + (size_t)y * (size_t)out_stride + (size_t)x * 4u;
        o[0] = (uint8_t)pal[idx][0];
        o[1] = (uint8_t)pal[idx][1];
        o[2] = (uint8_t)pal[idx][2];
        o[3] = have_alpha ? alpha[y * 4 + x] : (uint8_t)pal[idx][3];
      }
    }
  }
}

/* Generic block-compressed decoder: returns 0 on success, -1 if `fmt` is not a
 * DXT format we know.  `src` must hold ceil(w/4)*ceil(h/4)*blocksize bytes. */
static int dxt_decode_into(uint32_t fmt, const uint8_t *src, int width,
                           int height, uint8_t *out) {
  int bw = (width + 3) / 4, bh = (height + 3) / 4;
  int block_bytes;
  int bx, by;
  switch (fmt) {
    case GL_COMPRESSED_RGB_S3TC_DXT1_EXT:
    case GL_COMPRESSED_RGBA_S3TC_DXT1_EXT:
      block_bytes = 8;
      break;
    case GL_COMPRESSED_RGBA_S3TC_DXT3_EXT:
    case GL_COMPRESSED_RGBA_S3TC_DXT5_EXT:
      block_bytes = 16;
      break;
    default:
      return -1;
  }
  if (width <= 0 || height <= 0) return -1;
  memset(out, 0, (size_t)width * (size_t)height * 4u);
  for (by = 0; by < bh; by++) {
    for (bx = 0; bx < bw; bx++) {
      int px = bx * 4, py = by * 4;
      int cw = width - px, ch = height - py;
      uint8_t block[16 * 4];
      int x, y;
      if (cw > 4) cw = 4;
      if (ch > 4) ch = 4;
      if (cw <= 0 || ch <= 0) continue;
      dxt_block(fmt, src, block, 4 * 4);
      src += block_bytes;
      for (y = 0; y < ch; y++) {
        uint8_t *o = out + ((size_t)(py + y) * (size_t)width + (size_t)px) * 4u;
        for (x = 0; x < cw; x++) {
          o[x * 4 + 0] = block[(y * 4 + x) * 4 + 0];
          o[x * 4 + 1] = block[(y * 4 + x) * 4 + 1];
          o[x * 4 + 2] = block[(y * 4 + x) * 4 + 2];
          o[x * 4 + 3] = block[(y * 4 + x) * 4 + 3];
        }
      }
    }
  }
  return 0;
}

void glc_dxt_decode(uint32_t internalformat, const uint8_t *src, int width,
                    int height, uint8_t *rgba_out) {
  if (!src || !rgba_out) return;
  if (dxt_decode_into(internalformat, src, width, height, rgba_out) != 0)
    glc_warn_once(&g_warn_fmt, "dxt decode: 0x%X is not DXT1/3/5",
                  internalformat);
}

/* ---- small LRU-ish decode cache ---------------------------------------- */
typedef struct dxt_cache_entry {
  const uint8_t *src;
  int width, height;
  uint32_t fmt;
  uint32_t bytes;
  uint8_t *rgba;
  uint32_t stamp;
} dxt_cache_entry;

static dxt_cache_entry g_dxt_cache[GLC_DXT_CACHE_ENTRIES];
static uint32_t g_dxt_stamp;
static uint32_t g_dxt_bytes;

const uint8_t *glc_dxt_decode_cached(uint32_t internalformat, const uint8_t *src,
                                     int width, int height, int *was_cached) {
  uint32_t i, need = (uint32_t)width * (uint32_t)height * 4u;
  dxt_cache_entry *victim = NULL;
  if (was_cached) *was_cached = 0;
  if (!src || width <= 0 || height <= 0) return NULL;
  for (i = 0; i < GLC_DXT_CACHE_ENTRIES; i++) {
    if (g_dxt_cache[i].src == src && g_dxt_cache[i].width == width &&
        g_dxt_cache[i].height == height && g_dxt_cache[i].fmt == internalformat &&
        g_dxt_cache[i].rgba) {
      g_dxt_cache[i].stamp = ++g_dxt_stamp;
      if (was_cached) *was_cached = 1;
      return g_dxt_cache[i].rgba;
    }
  }
  if (need > GLC_DXT_CACHE_MAX_BYTES) return NULL;   /* too big to cache */
  for (i = 0; i < GLC_DXT_CACHE_ENTRIES; i++) {
    if (!g_dxt_cache[i].rgba) { victim = &g_dxt_cache[i]; break; }
    if (!victim || g_dxt_cache[i].stamp < victim->stamp) victim = &g_dxt_cache[i];
  }
  if (!victim) return NULL;
  if (victim->rgba) {
    g_dxt_bytes -= victim->bytes;
    glc_free(victim->rgba);
    victim->rgba = NULL;
    victim->bytes = 0;
  }
  victim->rgba = (uint8_t *)glc_alloc(need);
  if (!victim->rgba) return NULL;
  if (dxt_decode_into(internalformat, src, width, height, victim->rgba) != 0) {
    glc_free(victim->rgba);
    victim->rgba = NULL;
    return NULL;
  }
  victim->src = src;
  victim->width = width;
  victim->height = height;
  victim->fmt = internalformat;
  victim->bytes = need;
  victim->stamp = ++g_dxt_stamp;
  g_dxt_bytes += need;
  glc_stat_decompress((uint32_t)(width * height));
  return victim->rgba;
}

/* ---------------------------------------------------------------------- */
/* Unpacking guest textures into RGBA8                                    */
/* ---------------------------------------------------------------------- */
static int is_dxt_format(uint32_t f) {
  return f == GL_COMPRESSED_RGB_S3TC_DXT1_EXT ||
         f == GL_COMPRESSED_RGBA_S3TC_DXT1_EXT ||
         f == GL_COMPRESSED_RGBA_S3TC_DXT3_EXT ||
         f == GL_COMPRESSED_RGBA_S3TC_DXT5_EXT;
}

/* Size in bytes of one mip level in the guest's source layout, honouring
 * GL_UNPACK_ALIGNMENT/ROW_LENGTH the way GL would. */
uint32_t glc_texture_source_bytes(uint32_t format, uint32_t type, int w, int h) {
  uint32_t bpp;              /* bytes per pixel, 0 = unsupported */
  if (is_dxt_format(format)) {
    int blocks = ((w + 3) / 4) * ((h + 3) / 4);
    return (uint32_t)blocks * ((format == GL_COMPRESSED_RGB_S3TC_DXT1_EXT ||
                                format == GL_COMPRESSED_RGBA_S3TC_DXT1_EXT)
                                   ? 8u : 16u);
  }
  if (type != GL_UNSIGNED_BYTE) {
    /* the 16-bit packed forms are passed straight to GLES when it is up */
    if (type == GL_UNSIGNED_SHORT || type == GL_UNSIGNED_INT) {
      uint32_t c = 4;
      if (format == GL_RGB || format == GL_BGR) c = 3;
      if (format == GL_LUMINANCE || format == GL_ALPHA || format == GL_RED) c = 1;
      if (format == GL_LUMINANCE_ALPHA) c = 2;
      return (uint32_t)w * (uint32_t)h * c * 2u;
    }
    return (uint32_t)w * (uint32_t)h * 4u;
  }
  switch (format) {
    case GL_RGBA: case GL_BGRA: bpp = 4; break;
    case GL_RGB: case GL_BGR: bpp = 3; break;
    case GL_LUMINANCE: case GL_ALPHA: case GL_RED: bpp = 1; break;
    case GL_LUMINANCE_ALPHA: case GL_RG: bpp = 2; break;
    default: bpp = 4; break;
  }
  {
    uint32_t align = (uint32_t)(glc_st.unpack_alignment ? glc_st.unpack_alignment : 4);
    uint32_t row = (uint32_t)w * bpp;
    row = ((row + align - 1) / align) * align;
    return row * (uint32_t)h;
  }
}

/* Convert an UNSIGNED_BYTE source to RGBA8.  Returns a host buffer (caller
 * frees) or NULL when the format/type pair must be handed to GLES untouched. */
uint8_t *glc_texture_unpack_rgba(uint32_t format, uint32_t type, int w, int h,
                               const uint8_t *src, int row_stride) {
  uint8_t *out;
  int x, y;
  if (type != GL_UNSIGNED_BYTE) return NULL;
  out = (uint8_t *)glc_alloc((size_t)w * (size_t)h * 4u);
  if (!out) return NULL;
  for (y = 0; y < h; y++) {
    const uint8_t *s = src + (size_t)y * (size_t)row_stride;
    uint8_t *o = out + (size_t)y * (size_t)w * 4u;
    switch (format) {
      case GL_RGBA:
        memcpy(o, s, (size_t)w * 4u);
        break;
      case GL_BGRA:
        for (x = 0; x < w; x++) {
          o[x * 4 + 0] = s[x * 4 + 2];
          o[x * 4 + 1] = s[x * 4 + 1];
          o[x * 4 + 2] = s[x * 4 + 0];
          o[x * 4 + 3] = s[x * 4 + 3];
        }
        break;
      case GL_RGB:
        for (x = 0; x < w; x++) {
          o[x * 4 + 0] = s[x * 3 + 0];
          o[x * 4 + 1] = s[x * 3 + 1];
          o[x * 4 + 2] = s[x * 3 + 2];
          o[x * 4 + 3] = 255;
        }
        break;
      case GL_BGR:
        for (x = 0; x < w; x++) {
          o[x * 4 + 0] = s[x * 3 + 2];
          o[x * 4 + 1] = s[x * 3 + 1];
          o[x * 4 + 2] = s[x * 3 + 0];
          o[x * 4 + 3] = 255;
        }
        break;
      case GL_LUMINANCE: case GL_RED:
        for (x = 0; x < w; x++) {
          o[x * 4 + 0] = o[x * 4 + 1] = o[x * 4 + 2] = s[x];
          o[x * 4 + 3] = 255;
        }
        break;
      case GL_ALPHA:
        for (x = 0; x < w; x++) {
          o[x * 4 + 0] = o[x * 4 + 1] = o[x * 4 + 2] = 255;
          o[x * 4 + 3] = s[x];
        }
        break;
      case GL_LUMINANCE_ALPHA: case GL_RG:
        for (x = 0; x < w; x++) {
          o[x * 4 + 0] = o[x * 4 + 1] = o[x * 4 + 2] = s[x * 2];
          o[x * 4 + 3] = s[x * 2 + 1];
        }
        break;
      default:
        glc_free(out);
        glc_warn_once(&g_warn_fmt, "texture format 0x%X not unpacked", format);
        return NULL;
    }
  }
  return out;
}

/* ---------------------------------------------------------------------- */
/* Object management                                                      */
/* ---------------------------------------------------------------------- */
/* Drop every GL name after a context loss; ids and pending CPU data stay. */
void glc_texture_forget_gl_names(void) {
  int i, l;
  for (i = 0; i < GLC_MAX_TEXTURES; i++) {
    glc_texture *t = g_tex[i];
    if (!t) continue;
    t->gl_valid = 0;
    t->gl_name = 0;
    for (l = 0; l < GLC_TEX_MAX_LEVELS; l++) {
      /* the pixels are gone with the context: the level must be re-uploaded */
      if (t->lvl[l].defined && !t->lvl[l].rgba) t->lvl[l].defined = t->lvl[l].defined;
    }
    t->dirty = 1;
  }
}

void glc_texture_reset(void) {
  int i;
  for (i = 0; i < GLC_MAX_TEXTURES; i++) {
    glc_texture *t = g_tex[i];
    if (!t) continue;
    {
      int l;
      for (l = 0; l < GLC_TEX_MAX_LEVELS; l++) {
        if (t->lvl[l].rgba) glc_free(t->lvl[l].rgba);
      }
    }
    glc_free(t);
    g_tex[i] = NULL;
  }
  g_pending_bytes = 0;
  g_next_id = 1;
  for (i = 0; i < GLC_DXT_CACHE_ENTRIES; i++) {
    if (g_dxt_cache[i].rgba) glc_free(g_dxt_cache[i].rgba);
    memset(&g_dxt_cache[i], 0, sizeof g_dxt_cache[i]);
  }
  g_dxt_bytes = 0;
}

void glc_gen_textures(int n, uint32_t *out) {
  int i;
  if (n < 0) return;
  if (!out) return;
  for (i = 0; i < n; i++) {
    uint32_t id = g_next_id;
    uint32_t guard = 0;
    while (guard++ < GLC_MAX_TEXTURES && tex_of(id) != NULL) {
      id++;
      if (id > GLC_MAX_TEXTURES) id = 1;
    }
    if (id == 0 || id > GLC_MAX_TEXTURES || tex_of(id)) {
      glc_warn_once(&g_warn_unknown_id, "glGenTextures: table full (%d)",
                    GLC_MAX_TEXTURES);
      out[i] = 0;
      continue;
    }
    {
      glc_texture *t = tex_create_id(id);
      if (!t) {
        out[i] = 0;
        continue;
      }
      out[i] = id;
      g_next_id = id + 1;
      if (g_next_id > GLC_MAX_TEXTURES) g_next_id = 1;
    }
  }
}

void glc_delete_textures(int n, const uint32_t *ids) {
  int i;
  const glc_backend *d = glc_dev();
  if (!ids) return;
  for (i = 0; i < n; i++) {
    glc_texture *t = tex_of(ids[i]);
    int l;
    if (!t) {
      glc_warn_once(&g_warn_unknown_id, "glDeleteTextures(%u): unknown id",
                    ids[i]);
      continue;
    }
    if (t->gl_valid && d && d->delete_textures) {
      uint32_t name = t->gl_name;
      d->delete_textures(1, &name);
    }
    for (l = 0; l < GLC_TEX_MAX_LEVELS; l++) {
      if (t->lvl[l].rgba) {
        if (t->lvl[l].pending) g_pending_bytes -= (uint32_t)((size_t)t->lvl[l].width *
                                                          (size_t)t->lvl[l].height * 4u);
        glc_free(t->lvl[l].rgba);
        t->lvl[l].rgba = NULL;
      }
    }
    {
      int u;
      for (u = 0; u < GLC_MAX_TEXTURE_UNITS; u++)
        if (glc_st.a.bound_tex[u] == ids[i]) glc_st.a.bound_tex[u] = 0;
    }
    glc_free(t);
    g_tex[ids[i] - 1] = NULL;
  }
}

uint32_t glc_get_bound_texture(uint32_t target) {
  (void)target;
  return glc_st.a.bound_tex[glc_st.active_unit];
}

/* ---------------------------------------------------------------------- */
/* Uploading one level                                                    */
/* ---------------------------------------------------------------------- */
static void make_gl_name(glc_texture *t) {
  const glc_backend *d = glc_dev();
  if (!d || t->gl_valid) return;
  if (d->gen_textures) d->gen_textures(1, &t->gl_name);
  t->gl_valid = 1;
  /* (Re-)apply the sampler state, the defaults matter for mip completeness. */
  if (d->active_texture) d->active_texture(0);
  if (d->bind_texture) d->bind_texture(GL_TEXTURE_2D, t->gl_name);
  if (d->tex_parameteri) {
    d->tex_parameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, t->min_filter);
    d->tex_parameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, t->mag_filter);
    d->tex_parameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S,
                      t->wrap_s == GL_CLAMP ? GL_CLAMP_TO_EDGE : t->wrap_s);
    d->tex_parameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T,
                      t->wrap_t == GL_CLAMP ? GL_CLAMP_TO_EDGE : t->wrap_t);
  }
}

static void bind_gl_name(glc_texture *t, int unit) {
  const glc_backend *d = glc_dev();
  if (!d) return;
  if (d->active_texture) d->active_texture((unsigned)unit);
  if (d->bind_texture) d->bind_texture(GL_TEXTURE_2D, t ? t->gl_name : 0);
}

/* Upload level `level` from host memory in `format`/`type`. */
static int upload_level(glc_texture *t, int level, uint32_t internal_format,
                        int width, int height, uint32_t format, uint32_t type,
                        const uint8_t *host_pixels, int row_stride) {
  const glc_backend *d = glc_dev();
  int li = level_index(level);
  int compressed_src = is_dxt_format(internal_format) || is_dxt_format(format);
  uint32_t eff_internal;
  uint8_t *rgba = NULL;
  int uploaded = 0;

  if (li < 0) {
    glc_warn_once(&g_warn_fmt, "texture level %d beyond %d, dropped", level,
                  GLC_TEX_MAX_LEVELS);
    return -1;
  }
  if (width <= 0 || height <= 0) return -1;
  if (!host_pixels) {
    /* glTexImage2D with NULL pixels: allocate the level, no data. */
    eff_internal = compressed_src ? GL_RGBA8 : (internal_format ? internal_format
                                                               : GL_RGBA8);
    (void)eff_internal;
    g_diag_route = "nodata";      /* glTexImage2D with NULL pixels          */
    g_diag_uploaded = d ? 1 : 0;
    t->lvl[li].defined = 1;
    t->lvl[li].width = width;
    t->lvl[li].height = height;
    t->lvl[li].internal_format = internal_format ? internal_format : GL_RGBA8;
    t->lvl[li].format = format;
    if (d) {
      make_gl_name(t);
      bind_gl_name(t, 0);
      if (d->tex_image2d)
        d->tex_image2d(GL_TEXTURE_2D, level, GL_RGBA8, width, height, 0, GL_RGBA,
                       GL_UNSIGNED_BYTE, NULL);
    }
    return 0;
  }

  if (compressed_src) {
    uint32_t srcf = is_dxt_format(internal_format) ? internal_format : format;
    int cached = 0;
    g_diag_route = "dxt";
    const uint8_t *dec = glc_dxt_decode_cached(srcf, host_pixels, width, height,
                                               &cached);
    if (!dec) {
      g_diag_route = "fail";
      glc_warn_once(&g_warn_fmt, "DXT upload %dx%d failed (fmt 0x%X)", width,
                    height, srcf);
      return -1;
    }
    if (d) {
      make_gl_name(t);
      bind_gl_name(t, 0);
      if (d->pixel_storei) d->pixel_storei(GL_UNPACK_ALIGNMENT, 4);
      if (d->tex_image2d)
        d->tex_image2d(GL_TEXTURE_2D, level, GL_RGBA8, width, height, 0, GL_RGBA,
                       GL_UNSIGNED_BYTE, dec);
      uploaded = 1;
      glc_stat_upload();
    } else {
      /* keep a copy for the deferred upload */
      rgba = (uint8_t *)glc_alloc((size_t)width * (size_t)height * 4u);
      if (rgba) memcpy(rgba, dec, (size_t)width * (size_t)height * 4u);
    }
    if (!uploaded && rgba) {
      /* fall through to the pending store below */
    }
  } else {
    uint8_t *conv;
    g_diag_route = "conv";
    conv = glc_texture_unpack_rgba(format, type, width, height, host_pixels,
                                   row_stride);
    if (conv && diag_due(g_diag_convs)) {
      uint32_t srcbytes = glc_texture_source_bytes(format, type, width, height);
      uint32_t dstbytes = (uint32_t)width * (uint32_t)height * 4u;
      uint32_t hash = 0, distinct = 0;
      diag_bytes(conv, dstbytes, &hash, &distinct);
      glc_logf("texdiag: conv id=%u level=%d srcfmt=0x%X srctype=0x%X "
               "dstfmt=0x8058 srcbytes=%u dstbytes=%u %dx%d ok=%d fnv=%08X "
               "distinct=%u",
               t->id, level, format, type, srcbytes, dstbytes, width, height,
               dstbytes == (uint32_t)width * (uint32_t)height * 4u ? 1 : 0,
               hash, distinct);
    }
    if (conv) {
      if (d) {
        make_gl_name(t);
        bind_gl_name(t, 0);
        if (d->pixel_storei) d->pixel_storei(GL_UNPACK_ALIGNMENT, 4);
        if (d->tex_image2d)
          d->tex_image2d(GL_TEXTURE_2D, level, GL_RGBA8, width, height, 0,
                         GL_RGBA, GL_UNSIGNED_BYTE, conv);
        uploaded = 1;
        glc_stat_upload();
      } else {
        rgba = conv;
        conv = NULL;
      }
      if (conv) glc_free(conv);
      g_diag_convs++;
    } else if (d) {
      /* format/type pair GLES understands natively (e.g. 5_6_5). */
      g_diag_route = "native";
      make_gl_name(t);
      bind_gl_name(t, 0);
      if (d->pixel_storei)
        d->pixel_storei(GL_UNPACK_ALIGNMENT, glc_st.unpack_alignment);
      if (d->tex_image2d)
        d->tex_image2d(GL_TEXTURE_2D, level,
                       (int)(internal_format ? internal_format : GL_RGBA8), width,
                       height, 0, format, type, host_pixels);
      uploaded = 1;
      glc_stat_upload();
    } else {
      g_diag_route = "headless";
      glc_warn_once(&g_warn_fmt,
                    "headless upload of fmt 0x%X/type 0x%X not cached", format,
                    type);
    }
  }

  g_diag_uploaded = uploaded;
  t->lvl[li].defined = 1;
  t->lvl[li].width = width;
  t->lvl[li].height = height;
  t->lvl[li].internal_format = internal_format ? internal_format : GL_RGBA8;
  t->lvl[li].format = format;
  t->lvl[li].compressed = compressed_src;
  if (li == 0) {
    t->base_width = width;
    t->base_height = height;
    t->has_base = 1;
  }
  if (level + 1 > t->levels) t->levels = level + 1;

  if (!uploaded) {
    if (rgba) {
      uint32_t bytes = (uint32_t)width * (uint32_t)height * 4u;
      if (t->lvl[li].rgba) {
        if (t->lvl[li].pending) g_pending_bytes -= (uint32_t)((size_t)t->lvl[li].width *
                                                           (size_t)t->lvl[li].height * 4u);
        glc_free(t->lvl[li].rgba);
        t->lvl[li].rgba = NULL;
      }
      if (g_pending_bytes + bytes > GLC_PENDING_BUDGET) {
        glc_warn_once(&g_warn_pending,
                      "headless texture cache full (%u MB); level dropped",
                      GLC_PENDING_BUDGET / (1024 * 1024));
        glc_free(rgba);
      } else {
        t->lvl[li].rgba = rgba;
        t->lvl[li].pending = 1;
        g_pending_bytes += bytes;
      }
    }
    t->dirty = 1;
  } else {
    /* free a stale pending copy, if any */
    if (t->lvl[li].rgba) {
      if (t->lvl[li].pending) g_pending_bytes -= (uint32_t)((size_t)t->lvl[li].width *
                                                          (size_t)t->lvl[li].height * 4u);
      glc_free(t->lvl[li].rgba);
      t->lvl[li].rgba = NULL;
      t->lvl[li].pending = 0;
    }
    t->dirty = 0;
  }
  return 0;
}

/* Push every pending level of `t` to GLES. */
static void texture_flush_pending(glc_texture *t) {
  const glc_backend *d = glc_dev();
  int l;
  if (!d || !t) return;
  make_gl_name(t);
  for (l = 0; l < GLC_TEX_MAX_LEVELS; l++) {
    glc_tex_level *lv = &t->lvl[l];
    if (!lv->defined || !lv->pending || !lv->rgba) continue;
    bind_gl_name(t, 0);
    if (d->pixel_storei) d->pixel_storei(GL_UNPACK_ALIGNMENT, 4);
    if (d->tex_image2d)
      d->tex_image2d(GL_TEXTURE_2D, l, GL_RGBA8, lv->width, lv->height, 0, GL_RGBA,
                     GL_UNSIGNED_BYTE, lv->rgba);
    g_pending_bytes -= (uint32_t)((size_t)lv->width * (size_t)lv->height * 4u);
    glc_free(lv->rgba);
    lv->rgba = NULL;
    lv->pending = 0;
    glc_stat_upload();
  }
  t->dirty = 0;
}

void glc_texture_sync(void) {
  int i;
  for (i = 0; i < GLC_MAX_TEXTURES; i++) {
    if (g_tex[i]) texture_flush_pending(g_tex[i]);
  }
}

/* ---------------------------------------------------------------------- */
/* Binding                                                                */
/* ---------------------------------------------------------------------- */
void glc_bind_texture(uint32_t target, uint32_t id) {
  glc_texture *t;
  int unit = glc_st.active_unit;
  int created = 0;
  GLC_LIST_ONLY(GLL_BINDTEXTURE, (int)target, (int)id, 0, NULL, 0);
  if (unit < 0 || unit >= GLC_MAX_TEXTURE_UNITS) unit = 0;
  if (target != GL_TEXTURE_2D && target != GL_TEXTURE_1D &&
      target != GL_TEXTURE_3D && target != GL_TEXTURE_CUBE_MAP) {
    glc_warn_once(&g_warn_params, "glBindTexture(0x%X) unsupported", target);
    return;
  }
  if (target != GL_TEXTURE_2D) {
    glc_warn_once(&g_warn_params,
                  "glBindTexture: only GL_TEXTURE_2D is emulated (got 0x%X)",
                  target);
    return;
  }
  if (id == 0) {
    if (diag_due(g_diag_binds))
      glc_logf("texdiag: bind #%u unit=%d id=0 (unbind)", g_diag_binds, unit);
    g_diag_binds++;
    glc_st.a.bound_tex[unit] = 0;
    glc_flush_batch();
    if (glc_dev() && glc_dev()->bind_texture) {
      if (glc_dev()->active_texture) glc_dev()->active_texture((unsigned)unit);
      glc_dev()->bind_texture(GL_TEXTURE_2D, 0);
    }
    return;
  }
  t = tex_of(id);
  if (!t) {
    if (srec_gui_fix) {
      /* GL 1.1 bind-creates: a name that is free becomes a new texture
       * object.  The engine deletes a 2D texture name immediately before
       * re-binding it when it (re)builds a font/UI image, so dropping this
       * bind sends the next upload into the previous object and the glyph
       * quads sample the wrong texture (grey placeholder blocks). */
      t = tex_create_id(id);
      if (t) {
        created = 1;
        g_next_id = id + 1;
        if (g_next_id > GLC_MAX_TEXTURES) g_next_id = 1;
      }
    }
    if (!t) {
      if (diag_due(g_diag_binds))
        glc_logf("texdiag: bind #%u unit=%d id=%u known=0 (dropped)",
                 g_diag_binds, unit, id);
      g_diag_binds++;
      glc_warn_once(&g_warn_unknown_id,
                    "glBindTexture(0x%X): id %u was never generated", target, id);
      return;
    }
  }
  glc_flush_batch();
  glc_st.a.bound_tex[unit] = id;
  if (glc_dev()) {
    make_gl_name(t);
    if (diag_due(g_diag_binds))
      glc_logf("texdiag: bind #%u unit=%d id=%u known=1 created=%d gl=%u "
               "%dx%d ifmt=0x%X levels=%d lvl0=%d dirty=%d",
               g_diag_binds, unit, id, created, t->gl_name, t->base_width,
               t->base_height, t->lvl[0].internal_format, t->levels,
               t->lvl[0].defined, t->dirty);
    g_diag_binds++;
    if (t->dirty || t->levels == 0) {
      /* nothing uploaded yet: at least create the storage */
      if (t->levels == 0) {
        /* Defer: binding an empty texture object is legal in GL. */
      }
      texture_flush_pending(t);
    }
  }
}

/* ---------------------------------------------------------------------- */
/* glTexImage2D / glTexSubImage2D                                         */
/* ---------------------------------------------------------------------- */
void glc_tex_image_2d(uint32_t target, int level, uint32_t internalformat,
                      int width, int height, int border, uint32_t format,
                      uint32_t type, uint32_t guest_addr) {
  glc_texture *t;
  uint32_t need;
  const uint8_t *src = NULL;
  int row_stride;
  uint32_t unit = (uint32_t)glc_st.active_unit;
  if (unit >= GLC_MAX_TEXTURE_UNITS) unit = 0;
  t = tex_of(glc_st.a.bound_tex[unit]);
  if (target != GL_TEXTURE_2D) {
    glc_warn_once(&g_warn_params, "glTexImage2D(target=0x%X) unsupported", target);
    return;
  }
  if (!t) {
    glc_warn_once(&g_warn_unknown_id,
                  "glTexImage2D with no texture bound (unit %u): ignored", unit);
    return;
  }
  if (width <= 0 || height <= 0) {
    glc_warn_once(&g_warn_params, "glTexImage2D(%dx%d) ignored", width, height);
    return;
  }
  if ((width & (width - 1)) || (height & (height - 1))) {
    glc_warn_once(&g_warn_pow2, "glTexImage2D(%dx%d): non-power-of-two (ES3 ok)",
                  width, height);
  }
  glc_flush_batch();
  need = glc_texture_source_bytes(is_dxt_format(internalformat) ? internalformat : format,
                      type, width, height);
  if (guest_addr) {
    src = glc_guest_ptr(guest_addr, need);
    if (!src) {
      glc_warn_once(&g_warn_params,
                    "glTexImage2D: guest buffer 0x%X+%u out of range", guest_addr,
                    need);
      return;
    }
  }
  {
    uint32_t bpp = 4;
    if (!is_dxt_format(format) && !is_dxt_format(internalformat)) {
      switch (format) {
        case GL_RGB: case GL_BGR: bpp = 3; break;
        case GL_LUMINANCE: case GL_ALPHA: case GL_RED: bpp = 1; break;
        case GL_LUMINANCE_ALPHA: case GL_RG: bpp = 2; break;
        default: bpp = 4; break;
      }
      row_stride = width * (int)bpp;
    } else {
      row_stride = width;   /* unused for compressed */
    }
  }
  {
    int rc;
    g_diag_uploaded = 0;
    g_diag_route = "?";
    rc = upload_level(t, level, internalformat, width, height, format, type,
                      src, row_stride);
    if (diag_due(g_diag_uploads)) {
      uint32_t hash = 0, distinct = 0;
      if (src && need) diag_bytes(src, need, &hash, &distinct);
      glc_logf("texdiag: upload #%u id=%u unit=%u level=%d ifmt=0x%X "
               "fmt=0x%X type=0x%X %dx%d src=0x%X bytes=%u fnv=%08X "
               "distinct=%u route=%s up=%d",
               g_diag_uploads, t->id, unit, level, internalformat, format,
               type, width, height, guest_addr, need, hash, distinct,
               g_diag_route, g_diag_uploaded);
    }
    g_diag_uploads++;
    if (rc == 0 && level == 0 && t->generate_mipmap && glc_dev())
      glc_generate_mipmap(target);
  }
}

void glc_tex_sub_image_2d(uint32_t target, int level, int x, int y, int w, int h,
                          uint32_t format, uint32_t type, uint32_t guest_addr) {
  glc_texture *t;
  int li = level_index(level);
  const glc_backend *d = glc_dev();
  const uint8_t *src;
  uint32_t need;
  uint32_t unit = (uint32_t)glc_st.active_unit;
  if (unit >= GLC_MAX_TEXTURE_UNITS) unit = 0;
  t = tex_of(glc_st.a.bound_tex[unit]);
  if (!t || li < 0) {
    glc_warn_once(&g_warn_unknown_id, "glTexSubImage2D with no texture bound");
    return;
  }
  if (t->lvl[li].compressed) {
    glc_warn_once(&g_warn_copy,
                  "glTexSubImage2D on a decompressed DXT texture: skipped");
    return;
  }
  if (!t->lvl[li].defined) {
    /* ES3 rejects glTexSubImage2D into an undefined level (INVALID_OPERATION),
     * so report it rather than issuing a call that cannot succeed. */
    if (diag_due(g_diag_uploads))
      glc_logf("texdiag: subupload #%u id=%u level=%d SKIPPED: level undefined "
               "(%dx%d at %d,%d)",
               g_diag_uploads, t->id, level, w, h, x, y);
    g_diag_uploads++;
    return;
  }
  need = glc_texture_source_bytes(format, type, w, h);
  src = guest_addr ? glc_guest_ptr(guest_addr, need) : NULL;
  if (!src) {
    glc_warn_once(&g_warn_params, "glTexSubImage2D: bad source buffer");
    return;
  }
  glc_flush_batch();
  if (!d) {
    if (t->lvl[li].rgba && t->lvl[li].pending) {
      /* patch the pending copy so a later sync uploads the right pixels */
      int row;
      uint8_t *conv = glc_texture_unpack_rgba(format, type, w, h, src, w * 4);
      if (conv) {
        for (row = 0; row < h; row++) {
          int py = y + row;
          if (py < 0 || py >= t->lvl[li].height) continue;
          memcpy(t->lvl[li].rgba + ((size_t)py * (size_t)t->lvl[li].width + (size_t)x) * 4u,
                 conv + (size_t)row * (size_t)w * 4u,
                 (size_t)w * 4u);
        }
        glc_free(conv);
      }
    }
    return;
  }
  make_gl_name(t);
  bind_gl_name(t, 0);
  if (d->pixel_storei) d->pixel_storei(GL_UNPACK_ALIGNMENT, glc_st.unpack_alignment);
  if (d->tex_sub_image2d)
    d->tex_sub_image2d(GL_TEXTURE_2D, level, x, y, w, h, format, type, src);
  if (diag_due(g_diag_uploads)) {
    uint32_t hash = 0, distinct = 0;
    diag_bytes(src, need, &hash, &distinct);
    glc_logf("texdiag: subupload #%u id=%u unit=%u level=%d fmt=0x%X "
             "type=0x%X %dx%d at %d,%d bytes=%u fnv=%08X distinct=%u",
             g_diag_uploads, t->id, unit, level, format, type, w, h, x, y,
             need, hash, distinct);
  }
  g_diag_uploads++;
  t->lvl[li].defined = 1;
}

void glc_copy_tex_image_2d(uint32_t target, int level, uint32_t internalformat,
                           int x, int y, int w, int h, int border) {
  glc_texture *t;
  const glc_backend *d = glc_dev();
  uint32_t unit = (uint32_t)glc_st.active_unit;
  (void)border;
  if (unit >= GLC_MAX_TEXTURE_UNITS) unit = 0;
  t = tex_of(glc_st.a.bound_tex[unit]);
  if (!t) {
    glc_warn_once(&g_warn_unknown_id, "glCopyTexImage2D with no texture bound");
    return;
  }
  glc_flush_batch();
  if (!d) {
    t->lvl[level_index(level) < 0 ? 0 : level].defined = 1;
    t->lvl[level_index(level) < 0 ? 0 : level].width = w;
    t->lvl[level_index(level) < 0 ? 0 : level].height = h;
    if (level == 0) { t->base_width = w; t->base_height = h; t->has_base = 1; }
    return;
  }
  make_gl_name(t);
  bind_gl_name(t, 0);
  if (d->copy_tex_image2d)
    d->copy_tex_image2d(GL_TEXTURE_2D, level,
                        (int)(internalformat ? internalformat : GL_RGBA8), x, y, w,
                        h, border);
  if (diag_due(g_diag_uploads))
    glc_logf("texdiag: copytex #%u id=%u level=%d ifmt=0x%X %dx%d at %d,%d",
             g_diag_uploads, t->id, level,
             internalformat ? internalformat : 0x8058u, w, h, x, y);
  g_diag_uploads++;
  t->lvl[level_index(level) < 0 ? 0 : level].defined = 1;
  t->lvl[level_index(level) < 0 ? 0 : level].width = w;
  t->lvl[level_index(level) < 0 ? 0 : level].height = h;
  if (level == 0) { t->base_width = w; t->base_height = h; t->has_base = 1; }
  glc_stat_upload();
}

void glc_copy_tex_sub_image_2d(uint32_t target, int level, int xoffset,
                               int yoffset, int x, int y, int w, int h) {
  glc_texture *t;
  const glc_backend *d = glc_dev();
  uint32_t unit = (uint32_t)glc_st.active_unit;
  if (unit >= GLC_MAX_TEXTURE_UNITS) unit = 0;
  t = tex_of(glc_st.a.bound_tex[unit]);
  if (!t) {
    glc_warn_once(&g_warn_unknown_id, "glCopyTexSubImage2D with no texture bound");
    return;
  }
  glc_flush_batch();
  if (!d) return;
  make_gl_name(t);
  bind_gl_name(t, 0);
  if (d->copy_tex_sub_image2d)
    d->copy_tex_sub_image2d(GL_TEXTURE_2D, level, xoffset, yoffset, x, y, w, h);
  if (level_index(level) >= 0) t->lvl[level_index(level)].defined = 1;
  (void)target;
}

void glc_generate_mipmap(uint32_t target) {
  glc_texture *t;
  const glc_backend *d = glc_dev();
  uint32_t unit = (uint32_t)glc_st.active_unit;
  if (unit >= GLC_MAX_TEXTURE_UNITS) unit = 0;
  t = tex_of(glc_st.a.bound_tex[unit]);
  if (!t) {
    glc_warn_once(&g_warn_unknown_id, "glGenerateMipmap with no texture bound");
    return;
  }
  if (!t->has_base) return;
  glc_flush_batch();
  if (!d) return;
  make_gl_name(t);
  bind_gl_name(t, 0);
  if (d->generate_mipmap) d->generate_mipmap(GL_TEXTURE_2D);
}

/* ---------------------------------------------------------------------- */
/* Parameters                                                             */
/* ---------------------------------------------------------------------- */
void glc_tex_parameteri(uint32_t target, uint32_t pname, int value) {
  glc_texture *t;
  const glc_backend *d;
  GLC_LIST_ONLY(GLL_TEXPARAMETERI, (int)target, (int)pname, value, NULL, 0);
  uint32_t unit = (uint32_t)glc_st.active_unit;
  if (unit >= GLC_MAX_TEXTURE_UNITS) unit = 0;
  t = tex_of(glc_st.a.bound_tex[unit]);
  if (!t) {
    glc_warn_once(&g_warn_unknown_id, "glTexParameteri with no texture bound");
    return;
  }
  if (target != GL_TEXTURE_2D) {
    glc_warn_once(&g_warn_params, "glTexParameteri(target=0x%X) ignored", target);
    return;
  }
  switch (pname) {
    case GL_TEXTURE_MIN_FILTER:
      switch ((uint32_t)value) {
        case GL_NEAREST: case GL_LINEAR: case GL_NEAREST_MIPMAP_NEAREST:
        case GL_LINEAR_MIPMAP_NEAREST: case GL_NEAREST_MIPMAP_LINEAR:
        case GL_LINEAR_MIPMAP_LINEAR:
          t->min_filter = value;
          break;
        default:
          glc_warn_once(&g_warn_params, "GL_TEXTURE_MIN_FILTER 0x%X ignored",
                        value);
          return;
      }
      break;
    case GL_TEXTURE_MAG_FILTER:
      if (value != GL_NEAREST && value != GL_LINEAR) {
        glc_warn_once(&g_warn_params, "GL_TEXTURE_MAG_FILTER 0x%X ignored",
                      value);
        return;
      }
      t->mag_filter = value;
      break;
    case GL_TEXTURE_WRAP_S:
    case GL_TEXTURE_WRAP_T:
      if (value != GL_REPEAT && value != GL_CLAMP && value != GL_CLAMP_TO_EDGE &&
          value != GL_MIRRORED_REPEAT) {
        glc_warn_once(&g_warn_params, "GL_TEXTURE_WRAP 0x%X ignored", value);
        return;
      }
      if (value == GL_CLAMP)
        glc_warn_once(&g_warn_params,
                      "GL_CLAMP -> GL_CLAMP_TO_EDGE (ES3 has no GL_CLAMP)");
      if (pname == GL_TEXTURE_WRAP_S) t->wrap_s = value;
      else t->wrap_t = value;
      break;
    case GL_GENERATE_MIPMAP:
      /* GL 1.x only: ES3 has no such texParameter pname, so this must not be
       * forwarded (it raised GL_INVALID_ENUM).  The flag makes the layer call
       * glGenerateMipmap after the level-0 upload instead. */
      t->generate_mipmap = value ? 1 : 0;
      return;
    case GL_TEXTURE_BASE_LEVEL:
      t->base_level = value;
      break;
    case GL_TEXTURE_MAX_LEVEL:
      t->max_level = value;
      break;
    case GL_TEXTURE_PRIORITY:
    case GL_TEXTURE_LOD_BIAS:
    case GL_TEXTURE_MAX_ANISOTROPY_EXT:
      /* accepted, no ES3 equivalent for fixed-function LOD bias/aniso. */
      glc_warn_once(&g_warn_params,
                    "glTexParameteri(0x%X): accepted, no ES3 equivalent", pname);
      return;
    case GL_TEXTURE_BORDER_COLOR:
      return;
    default:
      glc_warn_once(&g_warn_params, "glTexParameteri(0x%X) ignored", pname);
      return;
  }
  d = glc_dev();
  if (!d) return;
  make_gl_name(t);
  bind_gl_name(t, 0);
  if (d->tex_parameteri) {
    int v = value;
    if ((pname == GL_TEXTURE_WRAP_S || pname == GL_TEXTURE_WRAP_T) &&
        value == GL_CLAMP)
      v = GL_CLAMP_TO_EDGE;
    d->tex_parameteri(GL_TEXTURE_2D, pname, v);
  }
}

void glc_tex_parameterf(uint32_t target, uint32_t pname, float value) {
  float rec[1];
  rec[0] = value;
  GLC_LIST_ONLY(GLL_TEXPARAMETERF, (int)target, (int)pname, 0, rec, 1);
  glc_tex_parameteri(target, pname, (int)value);
}

void glc_tex_parameterfv(uint32_t target, uint32_t pname, const float *v) {
  static int warn;
  if (!v) return;
  if (pname == GL_TEXTURE_BORDER_COLOR) {
    glc_warn_once(&warn, "glTexParameterfv(GL_TEXTURE_BORDER_COLOR): ignored");
    return;
  }
  glc_tex_parameteri(target, pname, (int)v[0]);
}

/* ---------------------------------------------------------------------- */
/* Queries                                                                */
/* ---------------------------------------------------------------------- */
int glc_get_tex_level_parameteriv(uint32_t target, int level, uint32_t pname,
                                  int *out) {
  glc_texture *t;
  int li = level_index(level);
  uint32_t unit = (uint32_t)glc_st.active_unit;
  if (!out) return -1;
  if (unit >= GLC_MAX_TEXTURE_UNITS) unit = 0;
  t = tex_of(glc_st.a.bound_tex[unit]);
  if (target != GL_TEXTURE_2D) return -1;
  if (!t) {
    glc_warn_once(&g_warn_unknown_id,
                  "glGetTexLevelParameteriv with no texture bound");
    return -1;
  }
  if (li < 0 || !t->lvl[li].defined) {
    switch (pname) {
      case GL_TEXTURE_WIDTH: out[0] = 0; return 1;
      case GL_TEXTURE_HEIGHT: out[0] = 0; return 1;
      case GL_TEXTURE_INTERNAL_FORMAT:
        out[0] = (int)(t->lvl[0].internal_format ? t->lvl[0].internal_format
                                                 : GL_RGBA8);
        return 1;
      default: return -1;
    }
  }
  switch (pname) {
    case GL_TEXTURE_WIDTH: out[0] = t->lvl[li].width; return 1;
    case GL_TEXTURE_HEIGHT: out[0] = t->lvl[li].height; return 1;
    case GL_TEXTURE_BORDER: out[0] = 0; return 1;
    case GL_TEXTURE_INTERNAL_FORMAT:   /* == GL_TEXTURE_COMPONENTS */
      out[0] = (int)(t->lvl[li].internal_format ? t->lvl[li].internal_format
                                                : GL_RGBA8);
      return 1;
    case GL_TEXTURE_RED_SIZE:
    case GL_TEXTURE_GREEN_SIZE:
    case GL_TEXTURE_BLUE_SIZE:
      out[0] = 8;
      return 1;
    case GL_TEXTURE_ALPHA_SIZE:
      out[0] = 8;
      return 1;
    case GL_TEXTURE_LUMINANCE_SIZE:
      out[0] = (t->lvl[li].format == GL_LUMINANCE) ? 8 : 0;
      return 1;
    case GL_TEXTURE_INTENSITY_SIZE:
      out[0] = 0;
      return 1;
    default:
      glc_warn_once(&g_warn_params, "glGetTexLevelParameteriv(0x%X) unsupported",
                    pname);
      return -1;
  }
}

/* ---------------------------------------------------------------------- */
/* Port-facing upload helpers                                             */
/* ---------------------------------------------------------------------- */
int glc_texture_upload_rgba(uint32_t tex_id, int level, int width, int height,
                            const uint8_t *rgba, int generate_mips) {
  glc_texture *t = tex_of(tex_id);
  if (!t) {
    glc_warn_once(&g_warn_unknown_id, "upload_rgba: unknown texture %u", tex_id);
    return -1;
  }
  if (!rgba || width <= 0 || height <= 0) return -1;
  glc_st.a.bound_tex[glc_st.active_unit] = tex_id;
  if (upload_level(t, level, GL_RGBA8, width, height, GL_RGBA, GL_UNSIGNED_BYTE,
                   rgba, width * 4) != 0)
    return -1;
  if (generate_mips) glc_generate_mipmap(GL_TEXTURE_2D);
  return 0;
}

/* ---- the game's .xtc compiled texture bank ---------------------------- */
/* Container: MOS DATAFILE2.0, see port/formats/mosdf.py and xtc.py.  All we
 * need here is: find the TEXTURES/IMAGEDIRECTORY5 records, find one texture by
 * name, walk its mip table, decode each mip and upload it. */
static uint32_t rd32(const uint8_t *p) {
  return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
         ((uint32_t)p[3] << 24);
}

int glc_texture_upload_xtc(uint32_t tex_id, const uint8_t *bank, uint32_t size,
                           const char *name, int *out_width, int *out_height) {
  const uint8_t *dir;
  uint32_t dir_size = 0, i;
  int found = 0;
  glc_texture *t = tex_of(tex_id);

  if (!bank || size < 0x40 || !name) return -1;
  if (!t) {
    glc_warn_once(&g_warn_unknown_id, "upload_xtc: unknown texture %u", tex_id);
    return -1;
  }
  /* locate the directory entry payload (size from its record) */
  {
    uint32_t dir_off = rd32(bank + 0x18), data_off = rd32(bank + 0x20);
    uint32_t end = data_off ? data_off : size, rec;
    dir = NULL;
    if (dir_off > size || end > size) return -1;
    for (rec = dir_off; rec + 0x30 <= end; rec += 0x30) {
      char rn[16];
      int k;
      memcpy(rn, bank + rec, 16);
      if (rn[0] == 'I' && rn[1] == 'M' && rn[2] == 'A' && rn[3] == 'G' &&
          rn[4] == 'E') {
        uint32_t off = rd32(bank + rec + 0x20);
        uint32_t len = rd32(bank + rec + 0x24);
        if (off + len <= size) {
          dir = bank + off;
          dir_size = len;
        }
        break;
      }
      (void)k;
    }
  }
  if (!dir || dir_size < 0x20) {
    glc_warn_once(&g_warn_fmt, "upload_xtc: IMAGEDIRECTORY5 not found");
    return -2;
  }
  /* walk the directory records: 8-byte sentinel, u32 nameLen, name (4-aligned),
   * then 10 dwords of which [1]=mipCount [5]=w [6]=h [7]=formatId
   * [8]=mipTableOffset. */
  for (i = 0; i + 0x20 < dir_size; ) {
    uint32_t name_len;
    uint32_t nl_name;
    uint32_t p;
    if (!(dir[i] == 0xFF && dir[i + 1] == 0xFF && dir[i + 2] == 0xFF &&
          dir[i + 3] == 0xFF && dir[i + 4] == 0 && dir[i + 5] == 0 &&
          dir[i + 6] == 0 && dir[i + 7] == 0)) {
      i += 1;
      continue;
    }
    name_len = rd32(dir + i + 8);
    if (name_len == 0 || name_len > 63 || i + 12 + name_len > dir_size) {
      i += 4;
      continue;
    }
    nl_name = name_len;
    {
      const char *nm = (const char *)(dir + i + 12);
      int match = 1;
      uint32_t k;
      for (k = 0; k < nl_name; k++) {
        char a = nm[k], b = name[k];
        if (b == 0 || a != b) { match = 0; break; }
      }
      if (match && name[nl_name] != 0) match = 0;
      if (match) {
        p = i + 12 + ((nl_name + 3) & ~3u);
        if (p + 40 <= dir_size) {
          uint32_t mip_count = rd32(dir + p + 4);
          uint32_t width = rd32(dir + p + 20);
          uint32_t height = rd32(dir + p + 24);
          uint32_t format_id = rd32(dir + p + 28);
          uint32_t table_off = rd32(dir + p + 32);
          uint32_t lvl;
          uint32_t codec;
          (void)width;
          (void)height;
          switch (format_id) {
            case 0x20: case 0x2000: codec = GL_COMPRESSED_RGBA_S3TC_DXT1_EXT; break;
            case 0x800: codec = GL_COMPRESSED_RGBA_S3TC_DXT5_EXT; break;
            case 0x40: codec = 0; break;   /* RGBA32, handled below */
            default:
              glc_warn_once(&g_warn_fmt, "upload_xtc(%s): format 0x%X", name,
                            format_id);
              return -3;
          }
          if (mip_count == 0 || mip_count > GLC_TEX_MAX_LEVELS) mip_count = 1;
          if (table_off + 4 * mip_count > size) return -4;
          glc_st.a.bound_tex[glc_st.active_unit] = tex_id;
          for (lvl = 0; lvl < mip_count; lvl++) {
            uint32_t moff = rd32(bank + table_off + 4 * lvl);
            uint32_t hdr1, block_size, w, h, mfmt, pixel_off, pixel_bytes;
            if (moff + 0x28 > size) break;
            hdr1 = rd32(bank + moff + 4);
            block_size = rd32(bank + moff + 8);
            w = rd32(bank + moff + 12);
            h = rd32(bank + moff + 16);
            mfmt = rd32(bank + moff + 20);
            pixel_off = moff + ((hdr1 == 0x5000) ? 0x28u : 0x18u);
            pixel_bytes = (hdr1 == 0x5000) ? (block_size - 0x10u) : block_size;
            if (w == 0 || h == 0 || pixel_off + pixel_bytes > size) break;
            if (mfmt == 0x40) {
              /* RGBA32: upload straight through */
              if (upload_level(t, (int)lvl, GL_RGBA8, (int)w, (int)h, GL_RGBA,
                               GL_UNSIGNED_BYTE, bank + pixel_off, (int)(w * 4)) != 0)
                return -5;
            } else {
              uint32_t cf = (mfmt == 0x800) ? GL_COMPRESSED_RGBA_S3TC_DXT5_EXT
                                            : GL_COMPRESSED_RGBA_S3TC_DXT1_EXT;
              if (upload_level(t, (int)lvl, cf, (int)w, (int)h, cf,
                               GL_UNSIGNED_BYTE, bank + pixel_off, (int)w) != 0)
                return -5;
            }
            if (lvl == 0) {
              if (out_width) *out_width = (int)w;
              if (out_height) *out_height = (int)h;
            }
          }
          (void)codec;
          found = 1;
          break;
        }
      }
    }
    i += 12 + nl_name;
  }
  if (!found) {
    glc_warn_once(&g_warn_fmt, "upload_xtc: texture '%s' not in the bank", name);
    return -6;
  }
  return 0;
}

uint32_t glc_texture_gl_name(uint32_t id) {
  glc_texture *t = tex_of(id);
  if (!t || !glc_dev()) return 0;
  make_gl_name(t);
  if (t->dirty || t->levels == 0) texture_flush_pending(t);
  return t->gl_valid ? t->gl_name : 0;
}

/* 1x1 opaque white texture used for disabled texture units.  GLES requires a
 * complete sampler binding or the draw is dropped. */
static uint32_t g_dummy_gl_name;

uint32_t glc_dummy_texture(void) {
  const glc_backend *d = glc_dev();
  static const uint8_t white[4] = {0xFF, 0xFF, 0xFF, 0xFF};
  if (!d) return 0;
  if (g_dummy_gl_name) return g_dummy_gl_name;
  if (!d->gen_textures) return 0;
  d->gen_textures(1, &g_dummy_gl_name);
  if (!g_dummy_gl_name) return 0;
  d->bind_texture(GL_TEXTURE_2D, g_dummy_gl_name);
  if (d->tex_parameteri) {
    d->tex_parameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    d->tex_parameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    d->tex_parameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    d->tex_parameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
  }
  if (d->tex_image2d)
    d->tex_image2d(GL_TEXTURE_2D, 0, GL_RGBA8, 1, 1, 0, GL_RGBA,
                   GL_UNSIGNED_BYTE, white);
  return g_dummy_gl_name;
}

/* Metadata for the present/draw diagnostics in the GLES backend
 * (docs/evidence/fb_capture.md): what a logical texture id currently holds.
 * Returns 1 for a live object, 0 otherwise (the outputs are then zeroed). */
int glc_texture_describe(uint32_t id, int *w, int *h, uint32_t *ifmt,
                         int *levels, uint32_t *gl_name, int *gl_valid) {
  glc_texture *tex = tex_of(id);
  if (w) *w = 0;
  if (h) *h = 0;
  if (ifmt) *ifmt = 0;
  if (levels) *levels = 0;
  if (gl_name) *gl_name = 0;
  if (gl_valid) *gl_valid = 0;
  if (!tex) return 0;
  if (w) *w = tex->base_width;
  if (h) *h = tex->base_height;
  if (ifmt) *ifmt = tex->lvl[0].internal_format;
  if (levels) *levels = tex->levels;
  if (gl_name) *gl_name = tex->gl_name;
  if (gl_valid) *gl_valid = tex->gl_valid;
  return 1;
}
