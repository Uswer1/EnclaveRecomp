/* gl_png.c -- the smallest correct PNG writer the framebuffer capture needs.
 *
 * Why a private encoder: the layer must stay linkable in the freestanding host
 * test (no zlib, no libc beyond malloc) and the device build must not grow a
 * new dependency for a diagnostic.  PNG allows a deflate stream made of
 * *stored* (uncompressed) blocks, so the file is valid and every viewer reads
 * it without that we own a compressor: the format overhead is 5 bytes per
 * 64 KiB block, which for a downsampled 640-wide capture is negligible.
 *
 * The image is written as 8-bit RGBA (colour type 6), filter 0 on every row,
 * top-down.  Caller supplies the RGBA8 pixels and frees the result with
 * glc_free(); see gl_compat.h for the contract and
 * docs/evidence/fb_capture.md for the device use.
 *
 * Verified by the host unit test (test_gl.c, "PNG encoder" section) which
 * parses the produced bytes back with an independent CRC-32/adler-32 and a
 * stored-block inflater, and by Python's zlib/Pillow when the test writes the
 * file out.
 */
#include "gl_compat.h"

/* ---------------------------------------------------------------------- */
/* Checksums                                                              */
/* ---------------------------------------------------------------------- */
/* CRC-32, reflected polynomial 0xEDB88320 (PNG/zlib).  Table built once. */
static uint32_t g_crc_tab[256];
static int g_crc_ready;

static void crc_build(void) {
  uint32_t i, j, c;
  for (i = 0; i < 256u; i++) {
    c = i;
    for (j = 0; j < 8u; j++)
      c = (c & 1u) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
    g_crc_tab[i] = c;
  }
  g_crc_ready = 1;
}

/* Feed bytes into a running CRC (start 0xFFFFFFFF, final xor 0xFFFFFFFF). */
static uint32_t crc_feed(uint32_t crc, const uint8_t *p, size_t n) {
  if (!g_crc_ready) crc_build();
  while (n--) crc = g_crc_tab[(crc ^ *p++) & 0xFFu] ^ (crc >> 8);
  return crc;
}

/* adler32 of the *uncompressed* deflate payload, as the zlib trailer wants. */
static uint32_t adler32_of(const uint8_t *p, size_t n) {
  uint32_t a = 1, b = 0;
  while (n) {
    size_t k = n > 5552u ? 5552u : n;
    n -= k;
    while (k--) {
      a += *p++;
      b += a;
    }
    a %= 65521u;
    b %= 65521u;
  }
  return (b << 16) | a;
}

/* ---------------------------------------------------------------------- */
/* PNG assembly                                                           */
/* ---------------------------------------------------------------------- */
static void put_be32(uint8_t *p, uint32_t v) {
  p[0] = (uint8_t)(v >> 24);
  p[1] = (uint8_t)(v >> 16);
  p[2] = (uint8_t)(v >> 8);
  p[3] = (uint8_t)(v);
}

/* len, type, data, crc -- returns the bytes written (12 + len). */
static size_t put_chunk(uint8_t *dst, const char *type, const uint8_t *data,
                        size_t len) {
  uint32_t crc = 0xFFFFFFFFu;
  size_t i;
  put_be32(dst, (uint32_t)len);
  for (i = 0; i < 4u; i++) dst[4u + i] = (uint8_t)type[i];
  if (len && data) memcpy(dst + 8u, data, len);
  crc = crc_feed(crc, dst + 4u, 4u + len);
  put_be32(dst + 8u + len, crc ^ 0xFFFFFFFFu);
  return 12u + len;
}

uint8_t *glc_png_encode(const uint8_t *rgba, int w, int h, size_t *out_len) {
  static const uint8_t sig[8] = {0x89u, 'P', 'N', 'G', 0x0Du, 0x0Au, 0x1Au, 0x0Au};
  uint8_t ihdr[13];
  uint8_t *raw, *z, *out;
  size_t row, rawlen, blocks, zlen, total, off, n, i;

  if (out_len) *out_len = 0;
  if (!rgba || w <= 0 || h <= 0 || w > 65535 || h > 65535) return NULL;

  row = (size_t)w * 4u + 1u;                     /* filter byte + RGBA row  */
  rawlen = row * (size_t)h;
  blocks = (rawlen + 65534u) / 65535u;           /* stored deflate blocks   */
  zlen = 2u + (size_t)5u * blocks + rawlen + 4u; /* zlib hdr + blocks + adler */
  total = 8u + 25u + (12u + zlen) + 12u;         /* sig + IHDR + IDAT + IEND */

  raw = (uint8_t *)glc_alloc(rawlen);
  z = (uint8_t *)glc_alloc(zlen);
  out = (uint8_t *)glc_alloc(total);
  if (!raw || !z || !out) {
    glc_free(raw);
    glc_free(z);
    glc_free(out);
    return NULL;
  }

  /* 1. filtered scanlines: filter type 0 (None) before every row */
  off = 0;
  for (i = 0; i < (size_t)h; i++) {
    raw[off++] = 0;
    memcpy(raw + off, rgba + i * (size_t)w * 4u, (size_t)w * 4u);
    off += (size_t)w * 4u;
  }

  /* 2. zlib stream out of stored deflate blocks -- no compressor needed */
  off = 0;
  z[off++] = 0x78u;                 /* CMF: deflate, 32 KiB window          */
  z[off++] = 0x01u;                 /* FLG: no dict, fastest, check bits ok */
  n = 0;
  while (n < rawlen) {
    size_t blk = rawlen - n;
    uint32_t inv;
    if (blk > 65535u) blk = 65535u;
    inv = (uint32_t)(~blk) & 0xFFFFu;
    z[off++] = (uint8_t)((n + blk == rawlen) ? 1u : 0u);  /* BFINAL/BTYPE=00 */
    z[off++] = (uint8_t)(blk & 0xFFu);
    z[off++] = (uint8_t)((blk >> 8) & 0xFFu);
    z[off++] = (uint8_t)(inv & 0xFFu);
    z[off++] = (uint8_t)((inv >> 8) & 0xFFu);
    memcpy(z + off, raw + n, blk);
    off += blk;
    n += blk;
  }
  {
    uint32_t ad = adler32_of(raw, rawlen);
    z[off++] = (uint8_t)(ad >> 24);
    z[off++] = (uint8_t)(ad >> 16);
    z[off++] = (uint8_t)(ad >> 8);
    z[off++] = (uint8_t)(ad);
  }
  glc_free(raw);
  raw = NULL;
  if (off != zlen) {                /* internal consistency: never expected */
    glc_free(z);
    glc_free(out);
    return NULL;
  }

  /* 3. signature + chunks */
  memcpy(out, sig, 8u);
  off = 8u;
  put_be32(ihdr, (uint32_t)w);
  put_be32(ihdr + 4, (uint32_t)h);
  ihdr[8] = 8;                      /* bit depth                            */
  ihdr[9] = 6;                      /* colour type: truecolour + alpha      */
  ihdr[10] = 0;                     /* compression: deflate                 */
  ihdr[11] = 0;                     /* filter method: adaptive              */
  ihdr[12] = 0;                     /* interlace: none                      */
  off += put_chunk(out + off, "IHDR", ihdr, 13u);
  off += put_chunk(out + off, "IDAT", z, zlen);
  off += put_chunk(out + off, "IEND", NULL, 0u);
  glc_free(z);

  if (off != total) {               /* same consistency rule as above       */
    glc_free(out);
    return NULL;
  }
  if (out_len) *out_len = total;
  return out;
}
