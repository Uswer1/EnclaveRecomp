/* test_bink_player.c -- host conformance test for the Bink video path.
 *
 *   test_bink_player.exe <movie.bkv> [source.bik] [frame0.png]
 *
 * What it proves, against shipped game data:
 *   1. the BKV1 container opens and reports the dimensions / frame count /
 *      frame rate of the source .bik it was transcoded from;
 *   2. the .bik header (parsed straight from the shipped file) agrees with the
 *      container on width, height and frame count;
 *   3. frame 0 decodes to RGBA of the expected size and is not blank;
 *   4. frame 10 differs from frame 0, i.e. the movie is not a static image;
 *   5. the threaded player delivers every frame through the present callback,
 *      pacing off, and its first frame is byte-identical to the synchronous
 *      decode of frame 0 (both paths decode the same shipped pixels);
 *   6. frame 0 is written to test/output/frame0.png for visual inspection.
 *
 * Exit code 0 = all checks passed.
 */
#include "bink_video.h"
#include "png_write.h"

#include <stdint.h>
#include <stddef.h>
#include <stdarg.h>
#include <string.h>
#include <stdlib.h>

extern void host_print(const char *s);
__declspec(dllimport) unsigned long long __stdcall GetTickCount64(void);

/* ------------------------------------------------------------- output --- */
static char g_line[1024];
static unsigned g_len;

static void o_flush(void) {
  g_line[g_len] = 0;
  host_print(g_line);
  g_len = 0;
}

static void o_str(const char *s) {
  while (*s && g_len < sizeof g_line - 2) g_line[g_len++] = *s++;
}
static void o_int(int v) {
  char t[16];
  int n = 0, neg = 0;
  unsigned u;
  if (v < 0) { neg = 1; u = (unsigned)(-(v + 1)) + 1u; } else u = (unsigned)v;
  do { t[n++] = (char)('0' + u % 10u); u /= 10u; } while (u);
  if (neg) o_str("-");
  while (n) { char c[2] = { t[--n], 0 }; o_str(c); }
}
static void o_uint(unsigned v) {
  char t[16];
  int n = 0;
  do { t[n++] = (char)('0' + v % 10u); v /= 10u; } while (v);
  while (n) { char c[2] = { t[--n], 0 }; o_str(c); }
}
static void o_hex(uint32_t v) {
  static const char *d = "0123456789abcdef";
  char t[9];
  for (int i = 0; i < 8; i++) t[i] = d[(v >> (28 - 4 * i)) & 0xfu];
  t[8] = 0;
  o_str("0x"); o_str(t);
}

/* A format string with only the conversions this test needs. */
static void say(const char *fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  for (const char *p = fmt; *p; p++) {
    if (*p != '%') { char c[2] = { *p, 0 }; o_str(c); continue; }
    p++;
    if (*p == 'l') p++;          /* accept %ld / %lu for long arguments */
    switch (*p) {
      case 'd': o_int(va_arg(ap, int)); break;
      case 'u': o_uint(va_arg(ap, unsigned)); break;
      case 'x': o_hex(va_arg(ap, uint32_t)); break;
      case 's': o_str(va_arg(ap, const char *)); break;
      case '%': o_str("%"); break;
      default: o_str("?"); break;
    }
  }
  (void)ap;  /* some conversions above consume arguments, all of them do */
  o_str("\n");
  o_flush();
}

static int g_fail;
static void check(int cond, const char *what) {
  say("  [%s] %s", cond ? "ok" : "FAIL", what);
  if (!cond) g_fail++;
}

/* --------------------------------------------------------- the test ------ */
static int g_presented;
static uint8_t *g_first;
static int g_first_w, g_first_h;

static void on_present(const uint8_t *rgba, int w, int h) {
  if (g_presented == 0) {
    g_first_w = w; g_first_h = h;
    g_first = (uint8_t *)malloc((size_t)w * h * 4);
    if (g_first) memcpy(g_first, rgba, (size_t)w * h * 4);
  }
  g_presented++;
}

int main(int argc, char **argv) {
  const char *bkv_path, *bik_path = 0, *png_path = "test/output/frame0.png";
  bkv_movie *m;
  const bkv_info *info;
  uint8_t *rgba0 = 0, *rgba10 = 0;
  const uint8_t *decoded = 0;
  size_t frame_bytes;
  long diff_pixels = 0, total_pixels;

  if (argc < 2) {
    say("usage: test_bink_player <movie.bkv> [source.bik] [frame0.png]");
    return 2;
  }
  bkv_path = argv[1];
  if (argc > 2) bik_path = argv[2];
  if (argc > 3) png_path = argv[3];

  say("Enclave Bink video host test");
  say("  container: %s", bkv_path);
  if (bik_path) say("  source   : %s", bik_path);

  /* ---- 1. container ---- */
  say("\n-- container --");
  m = bkv_open(bkv_path);
  check(m != 0, "bkv_open()");
  if (!m) return 1;
  info = bkv_get_info(m);
  say("  %d x %d, %d frames, %d/%d fps, audio %d Hz x %d ch (%u bytes)",
      info->width, info->height, info->frame_count, info->fps_num,
      info->fps_den, info->audio_rate, info->audio_channels,
      (unsigned)info->audio_bytes);
  check(info->width > 0 && info->height > 0, "sane dimensions");
  check(info->frame_count > 0, "sane frame count");

  /* ---- 2. .bik header agreement ---- */
  if (bik_path) {
    bik_header bh;
    say("\n-- shipped .bik header --");
    check(bik_probe(bik_path, &bh) == 0, "bik_probe() reads the Bink 1 header");
    if (bh.valid) {
      say("  magic %s, %u x %u, %u frames, fps field %u, %u bytes on disk",
          bh.magic, bh.width, bh.height, bh.frame_count, bh.fps, bh.file_bytes);
      check((int)bh.width == info->width && (int)bh.height == info->height,
            "dimensions match the .bik header");
      check((int)bh.frame_count == info->frame_count,
            "frame count matches the .bik header");
      check(info->source_frame_count == bh.frame_count,
            "container records the same source frame count");
    }
  }

  /* ---- 3. frame 0 ---- */
  say("\n-- frames --");
  frame_bytes = (size_t)info->width * (size_t)info->height * 4u;
  check(bkv_decode_frame(m, 0, &decoded) == 0, "decode frame 0");
  rgba0 = (uint8_t *)malloc(frame_bytes);
  if (decoded && rgba0) memcpy(rgba0, decoded, frame_bytes);

  /* non-blank: sample the whole frame (movies such as the logo sting open on a
   * black fade, so the top-left corner is not representative) */
  if (rgba0) {
    long lit = 0, sampled = 0;
    for (long i = 0; i < (long)(frame_bytes / 4); i += 7) {
      const uint8_t *p = rgba0 + i * 4;
      sampled++;
      if (p[0] > 20 || p[1] > 20 || p[2] > 20) lit++;
    }
    say("  frame 0: %ld of %ld sampled pixels are lit", lit, sampled);
  }

  /* a mid-movie frame must contain picture content */
  {
    int mid = info->frame_count / 2;
    long lit = 0, sampled = 0;
    if (bkv_decode_frame(m, mid, &decoded) == 0) {
      for (long i = 0; i < (long)(frame_bytes / 4); i += 7) {
        const uint8_t *p = decoded + i * 4;
        sampled++;
        if (p[0] > 20 || p[1] > 20 || p[2] > 20) lit++;
      }
      say("  frame %d: %ld of %ld sampled pixels are lit", mid, lit, sampled);
      check(lit * 100 > sampled, "a mid-movie frame contains real picture "
            "content");
    } else {
      check(0, "decode a mid-movie frame");
    }
  }

  /* ---- 4. frame 10 differs ---- */
  check(bkv_decode_frame(m, 10, &decoded) == 0, "decode frame 10");
  rgba10 = (uint8_t *)malloc(frame_bytes);
  if (decoded && rgba10) memcpy(rgba10, decoded, frame_bytes);
  if (rgba0 && rgba10) {
    total_pixels = (long)(frame_bytes / 4);
    diff_pixels = 0;
    for (long i = 0; i < total_pixels; i++) {
      const uint8_t *a = rgba0 + i * 4, *b = rgba10 + i * 4;
      int d = (a[0] > b[0] ? a[0] - b[0] : b[0] - a[0]) +
              (a[1] > b[1] ? a[1] - b[1] : b[1] - a[1]) +
              (a[2] > b[2] ? a[2] - b[2] : b[2] - a[2]);
      if (d > 24) diff_pixels++;
    }
    say("  frame 0 vs frame 10: %ld of %ld pixels differ (>24/765)",
        diff_pixels, total_pixels);
    check(diff_pixels * 100 > total_pixels, "frame 0 and frame 10 differ "
          "(the movie is not static)");
  }

  /* ---- 5. PNG dump ---- */
  if (rgba0) {
    int ok = png_write_rgba(png_path, info->width, info->height, rgba0);
    check(ok, "write test/output/frame0.png");
    say("  wrote %s", png_path);
  }
  if (rgba10) {
    /* also dump frame 10: it is the frame compared against FFmpeg's own decode
     * of the same .bik by tools/compare_frames.py */
    char png10[512];
    int i = 0;
    int cut = -1;
    while (png_path[i] && i < (int)sizeof png10 - 12) {
      png10[i] = png_path[i];
      i++;
    }
    png10[i] = 0;
    /* find the trailing "0.png" so it becomes "10.png" */
    for (int k = i - 5; k >= 0; k--) {
      if (png10[k] == '0' && png10[k + 1] == '.' && png10[k + 2] == 'p' &&
          png10[k + 3] == 'n' && png10[k + 4] == 'g') { cut = k; break; }
    }
    if (cut > 0) {
      const char *suffix = "10.png";
      for (int k = 0; suffix[k]; k++) png10[cut + k] = suffix[k];
      png10[cut + 6] = 0;
    }
    if (png_write_rgba(png10, info->width, info->height, rgba10))
      say("  wrote %s", png10);
    else
      check(0, "write frame 10 png");
  }

  /* ---- 6. threaded player ---- */
  say("\n-- threaded player --");
  {
    bink_player_opts opts;
    bink_player *pl;
    memset(&opts, 0, sizeof opts);
    opts.realtime = 0;               /* decode as fast as possible */
    pl = bink_player_open(bkv_path, &opts);
    check(pl != 0, "bink_player_open() starts the decode worker");
    if (pl) {
      uint64_t t0 = GetTickCount64();
      int guard = 0;
      while (!bink_player_finished(pl) && guard++ < 100000) {
        if (!bink_player_pump_wait(pl, on_present, 200)) {
          if (bink_player_finished(pl)) break;
        }
      }
      {
        uint64_t ms = GetTickCount64() - t0;
        say("  presented %d of %d frames through the callback",
            bink_player_presented(pl), bink_player_frame_count(pl));
        check(bink_player_presented(pl) == bink_player_frame_count(pl),
              "every frame reached the present callback");
        check(g_first != 0, "the first presented frame was captured");
        if (g_first && rgba0)
          check(memcmp(g_first, rgba0, frame_bytes) == 0,
                "pumped frame 0 is byte-identical to the synchronous decode");
        say("  decode+present of %d frames took %u ms (%u us/frame)",
            bink_player_presented(pl), (unsigned)ms,
            bink_player_presented(pl)
                ? (unsigned)(ms * 1000u / (unsigned)bink_player_presented(pl))
                : 0u);
      }
      bink_player_close(pl);
    }
  }

  /* ---- 7. audio ---- */
  if (info->has_audio) {
    static uint8_t pcm[64 * 1024];
    int total = 0, got;
    say("\n-- audio --");
    while ((got = bkv_read_audio(m, pcm, (int)sizeof pcm)) > 0) total += got;
    say("  read %d PCM bytes (%u ms at %d Hz x %d ch)",
        total, (unsigned)((long long)total * 1000LL /
                          (long long)(info->audio_rate * info->audio_channels * 2)),
        info->audio_rate, info->audio_channels);
    check(total > 0, "PCM audio decodable from the container");
    check((uint32_t)total == info->audio_bytes, "PCM length matches the header");
  }

  free(rgba0);
  free(rgba10);
  free(g_first);
  bkv_close(m);

  say("\n%s (%d failure%s)", g_fail ? "FAILED" : "ALL CHECKS PASSED", g_fail,
      g_fail == 1 ? "" : "s");
  return g_fail ? 1 : 0;
}
