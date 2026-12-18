/* png_write.c -- minimal PNG writer for the host test (stored deflate blocks,
 * no compression, no zlib/libm dependency).  RGBA8 only.
 *
 * The test uses it to dump test/output/frame0.png so a human can look at a
 * frame that was decoded out of a shipped .bik without any extra tooling.
 */
#include "png_write.h"

#include <stdint.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>

/* provided by test/compat_host.c (freestanding Win32) */
int host_write_file(const char *path, const void *data, unsigned len);

static uint32_t crc_table[256];
static int crc_ready;

static void crc_init(void) {
  for (uint32_t n = 0; n < 256; n++) {
    uint32_t c = n;
    for (int k = 0; k < 8; k++)
      c = (c & 1) ? (0xedb88320u ^ (c >> 1)) : (c >> 1);
    crc_table[n] = c;
  }
  crc_ready = 1;
}

static uint32_t crc32_of(const uint8_t *buf, size_t n) {
  uint32_t c = 0xffffffffu;
  if (!crc_ready) crc_init();
  for (size_t i = 0; i < n; i++) c = crc_table[(c ^ buf[i]) & 0xffu] ^ (c >> 8);
  return c ^ 0xffffffffu;
}

static uint32_t adler32_of(const uint8_t *buf, size_t n) {
  uint32_t a = 1, b = 0;
  for (size_t i = 0; i < n; i++) { a = (a + buf[i]) % 65521u; b = (b + a) % 65521u; }
  return (b << 16) | a;
}

/* ---- growable byte buffer ------------------------------------------------ */
typedef struct { uint8_t *p; size_t n, cap; } buf_t;

static int buf_put(buf_t *b, const void *src, size_t n) {
  if (b->n + n > b->cap) {
    size_t cap = b->cap ? b->cap * 2 : 65536;
    while (cap < b->n + n) cap *= 2;
    uint8_t *np = (uint8_t *)realloc(b->p, cap);
    if (!np) return 0;
    b->p = np; b->cap = cap;
  }
  memcpy(b->p + b->n, src, n);
  b->n += n;
  return 1;
}

static int buf_u32(buf_t *b, uint32_t v) {
  uint8_t t[4] = { (uint8_t)(v >> 24), (uint8_t)(v >> 16),
                   (uint8_t)(v >> 8), (uint8_t)v };
  return buf_put(b, t, 4);
}

static int chunk(buf_t *out, const char *type, const uint8_t *data, size_t n) {
  buf_t body = {0, 0, 0};
  if (!buf_put(&body, type, 4)) return 0;
  if (n && !buf_put(&body, data, n)) { free(body.p); return 0; }
  if (!buf_u32(out, (uint32_t)n)) { free(body.p); return 0; }
  if (!buf_put(out, body.p, body.n)) { free(body.p); return 0; }
  if (!buf_u32(out, crc32_of(body.p, body.n))) { free(body.p); return 0; }
  free(body.p);
  return 1;
}

int png_write_rgba(const char *path, int w, int h, const uint8_t *rgba) {
  static const uint8_t sig[8] = { 0x89, 'P', 'N', 'G', 0x0d, 0x0a, 0x1a, 0x0a };
  buf_t out = {0, 0, 0}, raw = {0, 0, 0}, z = {0, 0, 0};
  uint8_t ihdr[13];
  int ok = 0;

  /* filtered scanlines: filter byte 0 then RGBA row */
  for (int y = 0; y < h; y++) {
    uint8_t zero = 0;
    if (!buf_put(&raw, &zero, 1)) goto done;
    if (!buf_put(&raw, rgba + (size_t)y * (size_t)w * 4, (size_t)w * 4)) goto done;
  }

  /* zlib stream with stored (uncompressed) deflate blocks */
  {
    uint8_t zh[2] = { 0x78, 0x01 };
    if (!buf_put(&z, zh, 2)) goto done;
    size_t pos = 0;
    do {
      size_t len = raw.n - pos;
      int final = 0;
      if (len > 65535) len = 65535; else final = 1;
      uint8_t bh[5];
      bh[0] = (uint8_t)(final ? 1 : 0);
      bh[1] = (uint8_t)(len & 0xff); bh[2] = (uint8_t)(len >> 8);
      bh[3] = (uint8_t)(~len & 0xff); bh[4] = (uint8_t)((~len >> 8) & 0xff);
      if (!buf_put(&z, bh, 5)) goto done;
      if (!buf_put(&z, raw.p + pos, len)) goto done;
      pos += len;
    } while (pos < raw.n);
    if (!buf_u32(&z, adler32_of(raw.p, raw.n))) goto done;
  }

  ihdr[0] = (uint8_t)(w >> 24); ihdr[1] = (uint8_t)(w >> 16);
  ihdr[2] = (uint8_t)(w >> 8);  ihdr[3] = (uint8_t)w;
  ihdr[4] = (uint8_t)(h >> 24); ihdr[5] = (uint8_t)(h >> 16);
  ihdr[6] = (uint8_t)(h >> 8);  ihdr[7] = (uint8_t)h;
  ihdr[8] = 8;   /* bit depth   */
  ihdr[9] = 6;   /* colour type RGBA */
  ihdr[10] = 0; ihdr[11] = 0; ihdr[12] = 0;

  if (!buf_put(&out, sig, 8)) goto done;
  if (!chunk(&out, "IHDR", ihdr, 13)) goto done;
  if (!chunk(&out, "IDAT", z.p, z.n)) goto done;
  if (!chunk(&out, "IEND", 0, 0)) goto done;
  ok = host_write_file(path, out.p, (unsigned)out.n);

done:
  free(out.p); free(raw.p); free(z.p);
  return ok;
}
