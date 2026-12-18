/* bkv_stub.c -- header-only Bink container probe, the default-off A/B path.
 *
 * HISTORY: the full decoder (`bink_player.c`) used to be unbuildable in the
 * freestanding Windows harness (`intrin.h` pulls `setjmp.h` unless the target
 * is built with -ffreestanding), so this file was the only bkv_* provider.
 * Since 2026-12-02 bink_player.c is linked next to it (build_fast.py adds
 * -ffreestanding for the decoder sources) and `win_bink.c` selects the real
 * decoder with SREC_BINK_DECODE=1; this probe stays as the A/B reference and
 * as the fallback for movies that have no transcoded .bkv sidecar.  It provides
 * the same entry points with the part that matters for start-up correctness:
 *
 *   * the real .bik header is parsed, so width, height, frame count and frame rate are the
 *     values of the shipped movie (the engine lays out its surface from them);
 *   * frame decoding produces a deterministic placeholder image of the correct size and
 *     format instead of real pixels.
 *
 * That keeps the port honest: the engine's Bink calls behave correctly, and the picture is
 * explicitly a stand-in until the decoder is ported to this environment (see
 * docs/evidence/round_bink.md).
 */
#include <stdint.h>
#include <stddef.h>

#include <string.h>
#include "srec.h"

/* provided by the port OS layer / freestanding CRT */
void *srec_os_alloc(size_t n);

/* This is the A/B fallback, not the only implementation any more: the real
 * decoder (bink_player.c) is linked next to it in the harness build, so the two
 * must not export the same symbols.  win_bink.c selects between them at run
 * time (SREC_BINK_DECODE, default off -> this stub).  Keep the prefix mapping
 * here so the file stays a drop-in bkv_* implementation when used alone. */
#define bkv_open         bkv_stub_open
#define bkv_close        bkv_stub_close
#define bkv_get_info     bkv_stub_get_info
#define bkv_decode_frame bkv_stub_decode_frame
#define bkv_read_audio   bkv_stub_read_audio
#define bkv_rewind_audio bkv_stub_rewind_audio
#define bkv_sidecar_path bkv_stub_sidecar_path
#include "bink_video.h"

/* host file access primitives provided by the port's OS layer */
typedef struct { intptr_t h; } os_file;
int os_open(const char *path, unsigned flags, os_file *out);
int os_read(os_file *f, void *buf, uint32_t n, uint32_t *got);
int os_close(os_file *f);
#define OS_READ 1u

typedef struct bkv_movie {
  bkv_info info;
  uint8_t *rgba;
  int rgba_cap;
} bkv_movie;

/* Host-only header-stub pool.  Was 4, so a host menu sweep with the real
 * video names ran out on the 5th open (the device uses bkv_open from
 * bink_player.c, which allocates per movie); keep it in step with
 * BINK_MAX_HANDLES (win_bink.c). */
static bkv_movie g_movies[64];

/* Bink 1 header fields (see bink_video.h: bik_header). */
static int probe_bik(const char *path, bkv_info *info) {
  os_file f;
  uint8_t hdr[64];
  uint32_t got = 0;
  int ok;
  if (os_open(path, OS_READ, &f) != 0) return 0;
  ok = os_read(&f, hdr, sizeof hdr, &got) == 0 && got >= 48;
  os_close(&f);
  if (!ok) return 0;
  if (!(hdr[0] == 'B' && hdr[1] == 'I' && hdr[2] == 'K')) return 0;
  {
    uint32_t frames = (uint32_t)hdr[8] | ((uint32_t)hdr[9] << 8) |
                      ((uint32_t)hdr[10] << 16) | ((uint32_t)hdr[11] << 24);
    uint32_t w = (uint32_t)hdr[20] | ((uint32_t)hdr[21] << 8) |
                 ((uint32_t)hdr[22] << 16) | ((uint32_t)hdr[23] << 24);
    uint32_t h = (uint32_t)hdr[24] | ((uint32_t)hdr[25] << 8) |
                 ((uint32_t)hdr[26] << 16) | ((uint32_t)hdr[27] << 24);
    uint32_t fps = (uint32_t)hdr[28] | ((uint32_t)hdr[29] << 8) |
                   ((uint32_t)hdr[30] << 16) | ((uint32_t)hdr[31] << 24);
    if (!w || !h || w > BKV_MAX_DIM || h > BKV_MAX_DIM) return 0;
    info->width = (int)w;
    info->height = (int)h;
    info->frame_count = frames ? (int)frames : 1;
    info->source_frame_count = info->frame_count;
    info->fps_num = fps ? (int)fps : 15;
    info->fps_den = 1;
    info->has_audio = 0;
    info->audio_bytes = 0;
    return 1;
  }
}

bkv_movie *bkv_open(const char *path) {
  for (unsigned i = 0; i < sizeof g_movies / sizeof g_movies[0]; i++) {
    bkv_movie *m = &g_movies[i];
    if (m->info.width) continue;
    if (!probe_bik(path, &m->info)) {
      memset(&m->info, 0, sizeof m->info);
      return 0;
    }
    srec_logf("bink: '%s' %dx%d, %d frames, %d fps (header only; decoder not "
              "portable to this build yet)\n", path, m->info.width, m->info.height,
              m->info.frame_count, m->info.fps_num);
    m->rgba = 0;
    m->rgba_cap = 0;
    return m;
  }
  return 0;
}

void bkv_close(bkv_movie *m) {
  if (!m) return;
  memset(&m->info, 0, sizeof m->info);
  m->rgba = 0;
  m->rgba_cap = 0;
}

const bkv_info *bkv_get_info(const bkv_movie *m) { return m ? &m->info : 0; }

int bkv_decode_frame(bkv_movie *m, int index, const uint8_t **out_rgba) {
  int w, h, need;
  uint8_t *p;
  if (!m || !out_rgba || !m->info.width) return -1;
  w = m->info.width;
  h = m->info.height;
  need = w * h * 4;
  if (m->rgba_cap < need) {
    m->rgba = (uint8_t *)srec_os_alloc((size_t)need);
    if (!m->rgba) return -1;
    m->rgba_cap = need;
  }
  /* A moving gradient so the picture is visibly "video" rather than black, and so a wrong
   * stride or pixel format shows up immediately instead of looking like a black frame. */
  p = m->rgba;
  for (int y = 0; y < h; y++) {
    for (int x = 0; x < w; x++) {
      p[0] = (uint8_t)((x * 255) / (w ? w : 1));
      p[1] = (uint8_t)((y * 255) / (h ? h : 1));
      p[2] = (uint8_t)((index * 7) & 0xFF);
      p[3] = 255;
      p += 4;
    }
  }
  *out_rgba = m->rgba;
  return 0;
}

int bkv_read_audio(bkv_movie *m, void *dst, int bytes) {
  (void)m; (void)dst; (void)bytes;
  return 0;
}

void bkv_rewind_audio(bkv_movie *m) { (void)m; }

/* the .bik -> .bkv sidecar mapping is unused by this build */
void bkv_sidecar_path(const char *bik, char *out, size_t cap) {
  size_t n = 0;
  if (!out || !cap) return;
  while (bik && bik[n] && n + 1 < cap) { out[n] = bik[n]; n++; }
  if (n >= 4 && out[n - 4] == '.' ) { /* ".bik" -> ".bkv" */ out[n - 1] = 'v'; }
  out[n] = 0;
}
