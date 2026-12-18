/* png_selftest.c -- host check for the framebuffer capture's PNG encoder.
 *
 * The device diagnostic writes fb_<n>.png through glc_png_encode(); a malformed
 * PNG would make that evidence useless, and the encoder is hand-written (no
 * zlib), so it gets its own byte-level test that does not trust it:
 *
 *   - the chunk walk re-derives every length and CRC-32 with an independent
 *     bit-at-a-time implementation,
 *   - the zlib stream is inflated by walking its stored deflate blocks (no zlib
 *     in this build) and its adler-32 trailer is recomputed,
 *   - the unfiltered payload must equal the input image byte for byte,
 *   - bad input must be refused.
 *
 * The bytes are also written to png_check.png (cwd = port/gles/build) so an
 * external decoder (Python zlib/Pillow) can confirm the file independently:
 *
 *   python port/gles/test/build_test.py --png
 *
 * Freestanding x86_64-pc-windows-msvc, no CRT: entry point mainCRTStartup,
 * linked against kernel32.Lib, exactly like test_gl.c and test_shim.c.
 */
#include <stdint.h>
#include <stddef.h>

#include "gl_compat.h"

/* ---------------------------------------------------------------------- */
/* Freestanding host support                                              */
/* ---------------------------------------------------------------------- */
extern void *__stdcall HeapAlloc(void *heap, unsigned flags, size_t bytes);
extern int __stdcall HeapFree(void *heap, unsigned flags, void *p);
extern void *__stdcall GetProcessHeap(void);
extern unsigned __stdcall GetStdHandle(unsigned which);
extern int __stdcall WriteFile(void *h, const void *buf, unsigned n,
                               unsigned *written, void *ov);
extern void *__stdcall CreateFileA(const char *name, unsigned access,
                                   unsigned share, void *sa, unsigned disp,
                                   unsigned flags, void *tmpl);
extern int __stdcall CloseHandle(void *h);
extern void __stdcall ExitProcess(unsigned code);

#define HEAP_ZERO_MEMORY 0x00000008u
#define STD_OUTPUT_HANDLE ((unsigned)-11)

int _fltused = 1;

void *memcpy(void *dst, const void *src, size_t n) {
  unsigned char *d = (unsigned char *)dst;
  const unsigned char *s = (const unsigned char *)src;
  size_t i;
  for (i = 0; i < n; i++) d[i] = s[i];
  return dst;
}
void *memmove(void *dst, const void *src, size_t n) {
  unsigned char *d = (unsigned char *)dst;
  const unsigned char *s = (const unsigned char *)src;
  size_t i;
  if (d == s || n == 0) return dst;
  if (d < s) {
    for (i = 0; i < n; i++) d[i] = s[i];
  } else {
    i = n;
    while (i--) d[i] = s[i];
  }
  return dst;
}
void *memset(void *dst, int c, size_t n) {
  unsigned char *d = (unsigned char *)dst;
  size_t i;
  for (i = 0; i < n; i++) d[i] = (unsigned char)c;
  return dst;
}
int memcmp(const void *a, const void *b, size_t n) {
  const unsigned char *x = (const unsigned char *)a;
  const unsigned char *y = (const unsigned char *)b;
  size_t i;
  for (i = 0; i < n; i++) {
    if (x[i] != y[i]) return (int)x[i] - (int)y[i];
  }
  return 0;
}
size_t strlen(const char *s) {
  size_t n = 0;
  while (s && s[n]) n++;
  return n;
}
int strcmp(const char *a, const char *b) {
  while (*a && *a == *b) { a++; b++; }
  return (unsigned char)*a - (unsigned char)*b;
}
int strncmp(const char *a, const char *b, size_t n) {
  size_t i;
  for (i = 0; i < n; i++) {
    if (a[i] != b[i] || !a[i]) return (unsigned char)a[i] - (unsigned char)b[i];
  }
  return 0;
}
void *malloc(size_t n) {
  return HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, n);
}
void free(void *p) {
  if (p) HeapFree(GetProcessHeap(), 0, p);
}
void *realloc(void *p, size_t n) {
  extern size_t __stdcall HeapSize(void *heap, unsigned flags, const void *p);
  void *np = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, n);
  size_t old;
  if (!np) return NULL;
  if (p) {
    old = HeapSize(GetProcessHeap(), 0, p);
    memcpy(np, p, old < n ? old : n);
    HeapFree(GetProcessHeap(), 0, p);
  }
  return np;
}

/* The layer's allocator hooks, supplied here so gl_png.c links without
 * gl_context.c (the real allocator lives there, but this test only needs the
 * encoder and deliberately does not pull in the whole GL layer). */
void glc_set_allocator(const glc_allocator *a) { (void)a; }
void *glc_alloc(size_t n) { return malloc(n); }
void glc_free(void *p) { free(p); }

static void con_puts(const char *s) {
  unsigned written = 0;
  WriteFile((void *)(uintptr_t)GetStdHandle(STD_OUTPUT_HANDLE), s,
            (unsigned)strlen(s), &written, NULL);
}

static int g_checks;
static int g_failures;

static void print_int(long v) {
  char buf[24];
  char tmp[24];
  int i = 0, n = 0;
  if (v < 0) {
    con_puts("-");
    v = -v;
  }
  do {
    tmp[n++] = (char)('0' + (int)(v % 10));
    v /= 10;
  } while (v);
  while (n) buf[i++] = tmp[--n];
  buf[i] = 0;
  con_puts(buf);
}

static void check(int ok, const char *what) {
  g_checks++;
  con_puts(ok ? "PASS " : "FAIL ");
  if (!ok) g_failures++;
  con_puts(what);
  con_puts("\n");
}

/* ---------------------------------------------------------------------- */
/* Independent format checks                                              */
/* ---------------------------------------------------------------------- */
/* CRC-32 (PNG/zlib), bit at a time: deliberately not the encoder's table. */
static unsigned test_crc32(const unsigned char *p, unsigned n) {
  unsigned c = 0xFFFFFFFFu, i, k;
  for (i = 0; i < n; i++) {
    c ^= p[i];
    for (k = 0; k < 8; k++) c = (c & 1u) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
  }
  return c ^ 0xFFFFFFFFu;
}

static unsigned be32(const unsigned char *p) {
  return ((unsigned)p[0] << 24) | ((unsigned)p[1] << 16) |
         ((unsigned)p[2] << 8) | (unsigned)p[3];
}

static unsigned test_adler32(const unsigned char *p, unsigned n) {
  unsigned a = 1, b = 0, i;
  for (i = 0; i < n; i++) {
    a = (a + p[i]) % 65521u;
    b = (b + a) % 65521u;
  }
  return (b << 16) | a;
}

/* Hand the produced file to an external decoder (Python zlib/Pillow). */
static void write_check_png(const unsigned char *p, unsigned n) {
  void *h = CreateFileA("png_check.png", 0x40000000u /* GENERIC_WRITE */, 0,
                        NULL, 2 /* CREATE_ALWAYS */, 0x80u /* NORMAL */, NULL);
  unsigned written = 0;
  if (!h || h == (void *)(uintptr_t)-1) return;
  WriteFile(h, p, n, &written, NULL);
  CloseHandle(h);
  con_puts("wrote png_check.png: ");
  print_int((long)written);
  con_puts(" bytes\n");
}

void mainCRTStartup(void) {
  static const unsigned char img[4 * 3 * 4] = {
      0x7F, 0x7F, 0x7F, 0xFF,  0x00, 0x00, 0x00, 0xFF,
      0xFF, 0x10, 0x20, 0xFF,  0x00, 0xFF, 0x00, 0x80,
      0x11, 0x22, 0x33, 0xFF,  0x00, 0x00, 0x00, 0x00,
      0x80, 0x80, 0x80, 0xFF,  0x7F, 0x7F, 0x7F, 0xFF,
      0x01, 0x02, 0x03, 0x04,  0xFE, 0xFD, 0xFC, 0xFB,
      0x7F, 0x7F, 0x7F, 0xFF,  0x00, 0x00, 0x00, 0xFF};
  static unsigned char idat[4096];
  static unsigned char payload[4096];
  unsigned char *png;
  size_t len = 0;
  unsigned off, idat_len = 0, plen = 0, blk, i;
  int saw_ihdr = 0, saw_idat = 0, saw_iend = 0, crcs_ok = 1;

  con_puts("== framebuffer capture PNG encoder self-test ==\n");
  glc_set_allocator(NULL);          /* default: malloc/free above */

  png = glc_png_encode(img, 4, 3, &len);
  check(png != NULL && len > 57, "png: encodes a 4x3 RGBA image");
  if (!png) {
    con_puts("RESULT: FAIL\n");
    ExitProcess(1);
  }
  check((unsigned)len == 57u + 2u + 5u + (unsigned)(3u * (1u + 16u)) + 4u,
        "png: size = signature + IHDR + IDAT + IEND");
  check(png[0] == 0x89 && png[1] == 'P' && png[2] == 'N' && png[3] == 'G' &&
            png[4] == 0x0D && png[5] == 0x0A && png[6] == 0x1A && png[7] == 0x0A,
        "png: signature");

  /* chunk walk: lengths, CRCs, IHDR fields, IDAT collection */
  off = 8;
  while (off + 12u <= (unsigned)len) {
    unsigned clen = be32(png + off);
    unsigned char *type = png + off + 4u;
    unsigned char *data = png + off + 8u;
    unsigned crc;
    if (off + 12u + clen > (unsigned)len) { crcs_ok = 0; break; }
    crc = be32(png + off + 8u + clen);
    if (test_crc32(type, 4u + clen) != crc) crcs_ok = 0;
    if (type[0] == 'I' && type[1] == 'H' && type[2] == 'D' && type[3] == 'R') {
      saw_ihdr = 1;
      check(clen == 13u && be32(data) == 4u && be32(data + 4) == 3u &&
                data[8] == 8u && data[9] == 6u && data[10] == 0u &&
                data[11] == 0u && data[12] == 0u,
            "png: IHDR is 4x3, 8-bit RGBA, deflate, no interlace");
    } else if (type[0] == 'I' && type[1] == 'D' && type[2] == 'A' &&
               type[3] == 'T') {
      saw_idat = 1;
      idat_len = clen;
      if (clen > (unsigned)sizeof idat) clen = (unsigned)sizeof idat;
      memcpy(idat, data, clen);
    } else if (type[0] == 'I' && type[1] == 'E' && type[2] == 'N' &&
               type[3] == 'D') {
      saw_iend = 1;
    }
    off += 12u + clen;
  }
  check(saw_ihdr && saw_idat && saw_iend, "png: IHDR, IDAT and IEND present");
  check(crcs_ok, "png: every chunk CRC-32 matches (independent bitwise CRC)");
  check(off == (unsigned)len, "png: chunk walk ends exactly at the file size");

  /* stored-block inflate by hand */
  check(idat_len > 6u && idat[0] == 0x78 && idat[1] == 0x01,
        "png: zlib header 0x78 0x01 (deflate, 32 KiB window)");
  i = 2;
  while (i + 5u <= idat_len) {
    unsigned bfinal = idat[i] & 1u;
    unsigned btype = (idat[i] >> 1) & 3u;
    unsigned blen, nlen;
    int oktype = (btype == 0u);
    check(oktype, "png: deflate block type 00 (stored)");
    if (!oktype) break;
    blen = (unsigned)idat[i + 1] | ((unsigned)idat[i + 2] << 8);
    nlen = (unsigned)idat[i + 3] | ((unsigned)idat[i + 4] << 8);
    check((blen ^ nlen) == 0xFFFFu, "png: stored block LEN/NLEN complement");
    if ((blen ^ nlen) != 0xFFFFu) break;
    i += 5u;
    if (i + blen > idat_len) {
      check(0, "png: stored block lies inside IDAT");
      break;
    }
    for (blk = 0; blk < blen && plen < sizeof payload; blk++)
      payload[plen++] = idat[i + blk];
    i += blen;
    if (bfinal) break;
  }
  check(plen == 3u * (1u + 16u), "png: inflated payload = 3 filtered rows");
  check(plen >= 4u && test_adler32(payload, plen) == be32(idat + idat_len - 4u),
        "png: adler-32 trailer matches the payload");
  {
    int ok = 1, row, x;
    for (row = 0; row < 3; row++) {
      if (payload[(unsigned)row * 17u] != 0u) ok = 0;   /* filter 0 (None) */
      for (x = 0; x < 16; x++)
        if (payload[(unsigned)row * 17u + 1u + (unsigned)x] !=
            img[(unsigned)row * 16u + (unsigned)x])
          ok = 0;
    }
    check(ok, "png: unfiltered rows equal the input RGBA image");
  }
  {
    size_t file_len = len;          /* the refusal checks below reset `len` */
    write_check_png(png, (unsigned)file_len);
  }
  check(glc_png_encode(NULL, 4, 3, &len) == NULL && len == 0,
        "png: refuses a NULL image");
  check(glc_png_encode(img, 0, 3, &len) == NULL,
        "png: refuses a zero-width image");
  glc_free(png);

  con_puts("== ");
  print_int(g_checks);
  con_puts(" checks, ");
  print_int(g_failures);
  con_puts(" failures ==\n");
  if (g_failures) {
    con_puts("RESULT: FAIL\n");
    ExitProcess(1);
  }
  con_puts("RESULT: PASS\n");
  ExitProcess(0);
}
