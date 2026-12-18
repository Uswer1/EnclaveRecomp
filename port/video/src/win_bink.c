/* win_bink.c -- binkw32.dll-compatible Bink 1 video shim for the Enclave port.
 *
 * WHY
 *   The engine's media layer (MSystem.dll) imports 15 Bink 1 functions from
 *   binkw32.dll (verified with llvm-readobj --coff-imports on the shipped
 *   binary).  In the static recompilation that DLL is a translated guest module,
 *   so those imports bind to translated x86 code inside the guest.  This file
 *   answers the same imports from the host instead, backed by the transcoded
 *   movie (BKV1: MJPEG frames + PCM, see tools/transcode.py), so the engine gets
 *   real frames out of the shipped .bik files without running the translated
 *   Bink decoder or its Win32 display/audio dependeencies.
 *
 * ABI
 *   Same stdcall contract as every port/win32 shim: the guest calls through a
 *   thunk, the C function reads arguments from [esp+4+4n], writes the result to
 *   eax, restores esp and sets cpu->pc to the return address (WRET).  The
 *   thunks themselves come from port/extthunk (extthunk_register), which is why
 *   the loader only has to consult win_binkw32_override_import() before falling
 *   back to the translated export.
 *
 * HANDLES
 *   Bink 1 returns HBINK, a pointer to a struct the game may read (Width,
 *   Height, frame counters).  The offsets below were taken from the shipped
 *   binkw32.dll: BinkGetSummary() clears a 0x7c-byte summary and copies
 *   Width from BINK+0x14, Height from BINK+0x18, the frame rate from
 *   BINK+0x2bc/+0x2c0 and the frame count from BINK+0x8.  Each open allocates
 *   such a block in the port's permanent guest arena and stamps a handle index
 *   into it, so the game can read the struct and we can find our state again.
 */
#include <stdint.h>
#include <stddef.h>

#include "srec.h"        /* cpu_t, srec_logf, SREC_* arg helpers  */
#include "extthunk.h"

/* guest memory read used for Bink return-address logging */
uint32_t srec_dbg_rd(cpu_t *c, uint32_t a);

/* live video object captured at BinkOpen (SREC_BINK_PUMP) */
uint32_t srec_bink_video_ecx;

/* SREC_BINK_SKIP: report intro movies as already finished.
 * Defined here (the shim TU) so the value is the same one the shim reads;
 * host_main.c / mini.c refer to it as extern. */
int srec_bink_skip = 0;   /* default OFF: the 2026-12-02 device run showed that reporting the intro
                             movie as finished makes the engine re-open it and then halt the guest
                             (pc=0xbf16fa81 unmapped).  Enable only for experiments:
                             SREC_BINK_SKIP=1 on the host.  The real fix is the per-frame video pump
                             driver (see docs/evidence/level_render.md section 56). */
#include "surface_gate.h" /* plausibility checks on the blit arguments */
#include "bink_video.h"
#include "bink_shim.h"
#include "audio.h"       /* guest-PCM feed: Bink movie audio -> port mixer */

/* ==================================================================== */
/* Decoder selection: real .bkv decode vs. the header-only stub (A/B)   */
/* ==================================================================== */
/* The harness build links BOTH implementations: bink_player.c exports the real
 * bkv_* API, bkv_stub.c exports the same entry points with a bkv_stub_ prefix.
 * The Android build links only bink_player.c, so the stub symbols are absent
 * there (weak declarations below resolve to 0) and the real decoder is used
 * regardless of the switch.
 *
 *   SREC_BINK_DECODE=1   real decoder; default 0 = the previously verified
 *                        header-only stub (A/B reference, no behaviour change)
 *   SREC_BINK_DATA=dir   directory holding the transcoded .bkv files when they
 *                        are not next to the .bik.  Host default when unset:
 *                        <game root>/port/video/data (where transcode.py and
 *                        the splash deploy scripts put them).
 *
 * Migration plan: once the device run proves the decoder, flip the default in
 * host_main.c / platform_android.c and delete the stub from the link. */
int srec_bink_decode = 0;
char srec_bink_data_dir[512];
/* Diagnostic only: when non-empty, BinkCopyToBuffer writes the rectangle it
 * just produced as a tightly packed raw file here (SREC_BINK_DUMP=<dir> on the
 * host harness).  Used by work/bink_verify.py to compare the engine's own
 * surface pixels with an independent decode. */
char srec_bink_dump_dir[512];

/* os_port.c's file layer (same os_file layout in both builds). */
#define BINK_OS_WRITE 2u
#define BINK_OS_CREATE 4u
#define BINK_OS_TRUNC 8u
typedef struct { intptr_t h; } bink_os_file;
extern int os_open(const char *path, unsigned flags, bink_os_file *out);
extern int os_write(bink_os_file *f, const void *buf, uint32_t n, uint32_t *wrote);
extern int os_close(bink_os_file *f);

extern bkv_movie *bkv_stub_open(const char *path) __attribute__((weak));
extern void bkv_stub_close(bkv_movie *m) __attribute__((weak));
extern const bkv_info *bkv_stub_get_info(const bkv_movie *m) __attribute__((weak));
extern int bkv_stub_decode_frame(bkv_movie *m, int index,
                                 const uint8_t **out_rgba) __attribute__((weak));
extern int bkv_stub_read_audio(bkv_movie *m, void *dst, int bytes) __attribute__((weak));
extern void bkv_stub_rewind_audio(bkv_movie *m) __attribute__((weak));

/* 1 when the real decoder is the one to use for this run. */
static int bink_use_real(void) {
  return srec_bink_decode != 0 || bkv_stub_open == 0;
}

/* Thin dispatchers so the entry points below do not care which decoder is
 * linked/selected.  The stub's symbols are weak: on Android they are 0 and
 * bink_use_real() is always true, so these never call through a null pointer.
 * `real` is the per-handle choice made at BinkOpen (a movie without a .bkv may
 * have fallen back to the stub while the run-wide switch is on), so it is a
 * parameter and not bink_use_real() at every call. */
static void mv_close(bkv_movie *m, int real) {
  if (!m) return;
  if (real) bkv_close(m); else bkv_stub_close(m);
}
static const bkv_info *mv_info(const bkv_movie *m, int real) {
  return real ? bkv_get_info(m) : bkv_stub_get_info(m);
}
static int mv_decode(bkv_movie *m, int index, const uint8_t **out_rgba,
                     int real) {
  return real ? bkv_decode_frame(m, index, out_rgba)
              : bkv_stub_decode_frame(m, index, out_rgba);
}

/* Host-only build switch (see build_fast.py): 1 = do not override the binkw32
 * imports, so the host harness binds the recompiled original decoder just like
 * the APK does.  The APK never compiles this file, so the default is enough. */
#ifndef SREC_NO_BINK_SHIM
#define SREC_NO_BINK_SHIM 0
#endif

/* Was 8.  The retail front end leaks one Bink handle per hover icon/movie it
 * opens (2026-12-18 device log, pid 6215: Gui_MainA01, A-01, A-01G, A-01C,
 * A-04, A-04C, A-04G, A-03 -> hslot 0..7, no BinkClose in between) and then
 * asks for A-03G; BinkOpen returned 0 ("no free handle") and the engine threw
 * at MTextureContainerBink.cpp:699 -> guest fault ld32 pc=0x10077b20 -> chess
 * fallback screen.  Original binkw32 had no 8-handle ceiling, so size the
 * table for a full menu sweep (menu + 5 items * (A, C, G)) and some slack. */
#define BINK_MAX_HANDLES 64

/* Offsets inside the guest-side BINK struct the game may inspect. */
#define BINK_OFF_FRAMECOUNT 0x08u
#define BINK_OFF_FRAMENUM   0x0cu   /* HBINK.FrameNum: current frame (1..Frames) */
#define BINK_OFF_WIDTH_LO   0x00u   /* HBINK.Width   (Bink 1)                   */
#define BINK_OFF_HEIGHT_LO  0x04u   /* HBINK.Height  (Bink 1)                   */
#define BINK_OFF_WIDTH      0x14u
#define BINK_OFF_HEIGHT     0x18u
#define BINK_OFF_FPSNUM     0x2bcu
#define BINK_OFF_FPSDEN     0x2c0u
#define BINK_OFF_MAGIC      0x300u   /* our own stamp: handle index + 1 */
#define BINK_GUEST_BYTES    0x340u
#define BINK_SUMMARY_BYTES  0x7cu   /* BinkGetSummary clears this much */

/* Bink 1 surface types (low byte of the BinkCopyToBuffer flags), numbered as
 * in the Bink 1 SDK (bink.h):
 *   0 = 8P (palettised), 1 = 24 (BGR), 2 = 24R (RGB),
 *   3 = 32 (BGRx), 4 = 32R (RGBx), 5 = 32A (BGRA), 6 = 32RA (RGBA),
 *   7 = 4444, 8 = 5551, 9 = 555, 10 = 565, 11 = 655, 12 = 664.
 *
 * The previous table was shifted by +1 (BINK_SURF32R was 5), so the
 * engine's surface 5 (flags 0x80000005, BINKSURFACE32A = BGRA with alpha)
 * was filled with R,G,B,A instead of B,G,R,A.  The engine's video texture
 * upload swaps R/B itself (verified: the gltex FNV hash of a 512x512
 * Gui_Logo_02 frame equals the BGR-swapped surface dump, device log
 * 19:49:33.978 gltex #1341 fnv=4b0f536c), so writing RGBA into surface 5
 * produced a red/blue-swapped movie picture. */
#define BINK_SURF8P     0
#define BINK_SURF24     1
#define BINK_SURF24R    2
#define BINK_SURF32     3
#define BINK_SURF32R    4
#define BINK_SURF32A    5
#define BINK_SURF32RA   6
#define BINK_SURF4444   7
#define BINK_SURF5551   8
#define BINK_SURF555    9
#define BINK_SURF565    10
#define BINK_SURF655    11
#define BINK_SURF664    12

/* ------------------------------------------------------------------ state */
typedef struct bink_handle {
  int        used;
  bkv_movie *movie;
  uint32_t   guest;         /* HBINK the game holds                    */
  int        width, height;
  int        frames;
  int        cur;           /* frame the next CopyToBuffer reports     */
  float      fps;
  const uint8_t *rgba;      /* last decoded frame (movie-owned)        */
  int        have_frame;
  int        paused;
  uint32_t   last_flags;    /* logged once                             */
  uint64_t   next_due_ns;   /* wall deadline of the next movie frame   */
  int        have_presented;
  int        is_real;       /* 1 = pixels come from bink_player.c      */
  int        slot;          /* handle index, used in dump file names   */
  int        decoded_index; /* frame index currently in h->rgba        */
  unsigned   copies;        /* BinkCopyToBuffer calls for this movie   */
  uint32_t   last_hash;     /* destination hash of the previous copy   */
  int        last_distinct; /* distinct byte values in the previous    */
  /* per-handle call counters: the reopen diagnosis needs the first frames of
   * *each* handle, not just the first handles of the run (the old log used
   * run-wide static counters, so a reopened movie was invisible) */
  uint32_t   open_flags;
  unsigned   do_calls, next_calls, copy_calls, skipped_copies;
  /* ---- Bink movie audio: the .bkv PCM track, fed to the port mixer ---- */
  int        audio_active;      /* 1 when the movie has a usable PCM track  */
  int        audio_started;     /* anchor_ns valid                          */
  int        audio_eof;         /* audio track fully queued                 */
  int        audio_rate;        /* 22050                                    */
  int        audio_channels;    /* 1                                        */
  int        audio_block;       /* channels * bytes/sample (2)              */
  int        audio_fps_num;     /* movie frame rate, for frame -> audio pos */
  int        audio_fps_den;
  uint32_t   audio_total;       /* bytes in the .bkv audio track            */
  uint32_t   audio_pos;         /* source bytes queued so far               */
  uint32_t   audio_anchor_pos;  /* source position anchored at anchor_ns    */
  uint64_t   audio_anchor_ns;   /* wall time of the anchor                  */
  int32_t    audio_volume;      /* BinkSetVolume 0..32768 (default 32768)   */
  unsigned   audio_queued;      /* frames queued (diagnostics)              */
  unsigned   audio_seq;         /* BinkOpen order: a newer movie wins the feed */
} bink_handle;

/* <game root>/port/video/data/<stem>.bkv (host) or $SREC_BINK_DATA/<stem>.bkv
 * when the .bkv was not deployed next to the .bik.  Used by the real decoder
 * only; the stub reads the .bik header directly. */
static int bink_sidecar_from_data(const char *bik_host, char *out, unsigned cap) {
  extern const char *win32_get_root(void);
  const char *base = bik_host;
  const char *dir = 0;
  unsigned stem = 0, n = 0;
  if (!bik_host || !out || cap < 16u) return 0;
  for (unsigned i = 0; bik_host[i]; i++)
    if (bik_host[i] == '/' || bik_host[i] == '\\') base = bik_host + i + 1;
  while (base[stem] && base[stem] != '.') stem++;
  if (stem == 0) return 0;
  if (srec_bink_data_dir[0]) {
    dir = srec_bink_data_dir;
  } else {
    const char *root = win32_get_root();
    if (!root || !root[0]) return 0;
    while (root[n] && n + 1 < cap) { out[n] = root[n]; n++; }
    /* root has no trailing separator (win32_set_root strips it) */
    if (n + 18u > cap) return 0;
    for (const char *suf = "/port/video/data/"; *suf; suf++) out[n++] = *suf;
    if (n + stem + 5u > cap) return 0;
    for (unsigned i = 0; i < stem; i++) out[n++] = base[i];
    for (const char *ext = ".bkv"; *ext; ext++) out[n++] = *ext;
    out[n] = 0;
    return 1;
  }
  while (dir[n] && n + 1 < cap) { out[n] = dir[n]; n++; }
  if (n + 1u + stem + 5u > cap) return 0;
  if (n && out[n - 1] != '/' && out[n - 1] != '\\') out[n++] = '/';
  for (unsigned i = 0; i < stem; i++) out[n++] = base[i];
  for (const char *ext = ".bkv"; *ext; ext++) out[n++] = *ext;
  out[n] = 0;
  return 1;
}

/* Hash + "how many distinct byte values" over the rectangle the decoder just
 * wrote into the guest surface.  The hash is what identifies the frame (it is
 * checked against an independent decode); the distinct count is a cheap
 * "surface is not flat" signal and, for still-rich frames, saturates at 256. */
static void bink_surface_stats(cpu_t *c, uint32_t dest, uint32_t pitch,
                               int bpp, int width, int rows, uint32_t dx,
                               uint32_t dy, uint32_t *out_hash,
                               int *out_distinct, uint32_t *out_bytes) {
  uint64_t bits[4] = {0, 0, 0, 0};
  uint32_t h = 2166136261u;
  uint32_t bytes = 0;
  int distinct = 0;
  for (int y = 0; y < rows; y++) {
    uint32_t off = dest + (dy + (uint32_t)y) * pitch + dx * (uint32_t)bpp;
    uint32_t need = (uint32_t)width * (uint32_t)bpp;
    if (off > c->mem_size) break;
    if (off + need > c->mem_size) need = c->mem_size - off;
    for (uint32_t i = 0; i < need; i++) {
      uint8_t v = c->mem[off + i];
      bits[v >> 6] |= (uint64_t)1u << (v & 63u);
      h = (h ^ v) * 16777619u;
      bytes++;
    }
  }
  for (int i = 0; i < 4; i++) {
    uint64_t w = bits[i];
    while (w) { distinct += (int)(w & 1u); w >>= 1; }
  }
  *out_hash = h;
  *out_distinct = distinct;
  *out_bytes = bytes;
}

/* Diagnostic dump (SREC_BINK_DUMP=<dir>): write one copied rectangle as raw
 * tightly packed rows (width*bpp bytes per row, `rows` rows) so an external
 * checker can compare the engine's surface with an independent decode. */
static unsigned bink_put_uint(char *dst, unsigned at, unsigned cap,
                              unsigned v) {
  char tmp[12];
  unsigned n = 0;
  do { tmp[n++] = (char)('0' + (v % 10u)); v /= 10u; } while (v && n < 10u);
  while (n && at + 1u < cap) dst[at++] = tmp[--n];
  return at;
}

static void bink_dump_copy(cpu_t *c, uint32_t dest, uint32_t pitch, int bpp,
                           int width, int rows, uint32_t dx, uint32_t dy,
                           int slot, int frame, unsigned copy) {
  char path[640];
  unsigned n = 0;
  bink_os_file f;
  if (!srec_bink_dump_dir[0] || rows <= 0 || width <= 0) return;
  while (srec_bink_dump_dir[n] && n + 64u < sizeof path) {
    path[n] = srec_bink_dump_dir[n];
    n++;
  }
  if (n && path[n - 1] != '/' && path[n - 1] != '\\') path[n++] = '/';
  {
    const char *pre = "m";
    while (*pre && n + 1u < sizeof path) path[n++] = *pre++;
  }
  n = bink_put_uint(path, n, sizeof path, (unsigned)slot);
  path[n++] = '_'; path[n++] = 'c';
  n = bink_put_uint(path, n, sizeof path, copy);
  path[n++] = '_'; path[n++] = 'f';
  n = bink_put_uint(path, n, sizeof path, (unsigned)frame);
  {
    const char *ext = ".raw";
    while (*ext && n + 1u < sizeof path) path[n++] = *ext++;
  }
  path[n] = 0;
  if (os_open(path, BINK_OS_WRITE | BINK_OS_CREATE | BINK_OS_TRUNC, &f) != 0)
    return;
  for (int y = 0; y < rows; y++) {
    uint32_t off = dest + (dy + (uint32_t)y) * pitch + dx * (uint32_t)bpp;
    uint32_t need = (uint32_t)width * (uint32_t)bpp;
    uint32_t wrote = 0;
    if (off > c->mem_size) break;
    if (off + need > c->mem_size) need = c->mem_size - off;
    if (need) os_write(&f, c->mem + off, need, &wrote);
  }
  os_close(&f);
}

static bink_handle g_bink[BINK_MAX_HANDLES];
static int g_shim_imports;
static const char *g_shim_error = "";
static uint32_t g_timer_zero;
static int g_timer_started;


/* ---------------------------------------------------------- call census
 * Counts every binkw32 entry point the engine actually calls, so we can see the
 * contract it uses (the intro presents one frame and stops; this tells us
 * whether it keeps polling BinkWait or stops calling the video API at all).
 */
static unsigned g_calls[10];
static unsigned g_call_total;
static const char *const g_call_name[] = {
  "Open", "Close", "DoFrame", "NextFrame", "Wait", "Goto", "Pause",
  "CopyToBuffer", "GetSummary", "audio"
};
static void bink_note_call(int which) {
  if (which >= 0 && which < 10) g_calls[which]++;
  g_call_total++;
  if (g_call_total <= 40u)
    srec_logf("bink call #%u: %s\n", g_call_total,
              (which >= 0 && which < 10) ? g_call_name[which] : "?");
  if (g_call_total % 200u == 0u)
    srec_logf("bink calls: open=%u close=%u do=%u next=%u wait=%u goto=%u "
              "pause=%u copy=%u summary=%u audio=%u\n",
              g_calls[0], g_calls[1], g_calls[2], g_calls[3], g_calls[4],
              g_calls[5], g_calls[6], g_calls[7], g_calls[8], g_calls[9]);
}

/* ----------------------------------------------------- guest plumbing */
static uint32_t g_ld32(cpu_t *c, uint32_t a) {
  uint32_t v = 0;
  if (a <= c->mem_size && 4u <= c->mem_size - a) {
    v = (uint32_t)c->mem[a] | ((uint32_t)c->mem[a + 1] << 8) |
        ((uint32_t)c->mem[a + 2] << 16) | ((uint32_t)c->mem[a + 3] << 24);
  }
  return v;
}
static void g_st32(cpu_t *c, uint32_t a, uint32_t v) {
  if (a <= c->mem_size && 4u <= c->mem_size - a) {
    c->mem[a] = (uint8_t)v;
    c->mem[a + 1] = (uint8_t)(v >> 8);
    c->mem[a + 2] = (uint8_t)(v >> 16);
    c->mem[a + 3] = (uint8_t)(v >> 24);
  }
}
static void g_fill(cpu_t *c, uint32_t a, uint32_t bytes, uint8_t v) {
  if (a > c->mem_size || bytes > c->mem_size - a) return;
  for (uint32_t i = 0; i < bytes; i++) c->mem[a + i] = v;
}
static uint32_t g_str(cpu_t *c, uint32_t addr, char *dst, uint32_t cap) {
  uint32_t n = 0;
  if (!cap) return 0;
  while (n + 1 < cap) {
    uint8_t ch;
    if (addr + n >= c->mem_size) break;
    ch = c->mem[addr + n];
    if (!ch) break;
    dst[n] = (char)ch;
    n++;
  }
  dst[n] = 0;
  return n;
}

#define BINK_BEGIN(cpu) uint32_t bink_sp_ = (cpu)->esp
#define BINK_ARG(cpu, n) g_ld32((cpu), bink_sp_ + 4u + 4u * (uint32_t)(n))
#define BINK_END(cpu, n)                                                    \
  do {                                                                     \
    uint32_t ra_ = g_ld32((cpu), bink_sp_);                                 \
    (cpu)->esp = bink_sp_ + 4u + 4u * (uint32_t)(n);                        \
    (cpu)->pc = ra_;                                                       \
  } while (0)
#define BINK_RET(cpu, n, v)                                                 \
  do {                                                                     \
    (cpu)->eax = (uint32_t)(v);                                            \
    BINK_END((cpu), (n));                                                   \
  } while (0)

/* Host path mapping: the Win32 shim resolves guest paths against the data root
 * (and the guest's current directory), which is exactly what BinkOpen needs. */
extern int win32_map_path_g(cpu_t *cpu, uint32_t addr, char *out, unsigned cap);
extern uint64_t os_tick_ms(void);
extern uint64_t srec_os_ticks(void);   /* ns monotonic clock (QPC / CLOCK_MONOTONIC) */

/* Frame clock for BinkWait: the runtime's monotonic ns clock (host: QPC,
 * Android: CLOCK_MONOTONIC) is ms-accurate; os_tick_ms() on the host is
 * GetTickCount with its 15.6 ms default granularity and would quantise a
 * 30 fps movie to 21/30 fps.  The engine's movie pump polls BinkWait once per
 * rendered frame and advances one movie frame whenever it returns 0. */
static uint64_t bink_now_ns(void) { return srec_os_ticks(); }
static uint64_t bink_frame_ns(const bink_handle *h) {
  double fps = (h && h->fps > 0.5f && h->fps < 240.0f) ? (double)h->fps : 30.0;
  return (uint64_t)(1000000000.0 / fps);
}

/* --------------------------------------------------------------- helpers */
static bink_handle *handle_of(uint32_t guest) {
  int idx;
  if (guest < BINK_GUEST_BYTES) return 0;
  for (int i = 0; i < BINK_MAX_HANDLES; i++)
    if (g_bink[i].used && g_bink[i].guest == guest) return &g_bink[i];
  /* a stale or foreign pointer: recover the index from our stamp if possible */
  if (g_cpu && (idx = (int)(g_ld32(g_cpu, guest + BINK_OFF_MAGIC) & 0xff)) > 0 &&
      idx <= BINK_MAX_HANDLES && g_bink[idx - 1].used &&
      g_bink[idx - 1].guest == guest)
    return &g_bink[idx - 1];
  return 0;
}

/* ==================================================================== */
/* Bink movie audio: .bkv PCM track -> port mixer (guest-PCM feed)       */
/* ==================================================================== */
/* The engine lets binkw32 play a movie's audio track itself:
 *   BinkSetSoundSystem(BinkOpenDirectSound, ds) + BinkSetSoundTrack at init,
 *   BinkSetVolume(hb, track, 0..32768) around BinkOpen, and Bink mixes the
 *   decoded audio into DirectSound.  The port's engine path used to answer
 *   every Bink audio entry point with a no-op ("video-only path"), so the
 *   retail intro / menu movies were silent (the Java splash was audible only
 *   because bink_android.c has its own AAudio stream over bkv_read_audio()).
 *
 * All .bkv audio tracks are 22050 Hz mono 16-bit PCM (a few movies have none).
 * The PCM is handed to the port mixer through the same guest-PCM feed the
 * winmm waveOut path uses (audio_guest_pcm_*: a 2 s ring that the mixer
 * resamples to 48 kHz and sums into the AAudio / host output).
 *
 * One handle owns the feed at a time: the engine opens a new movie unpaused
 * and pauses the previous one (BinkPause(h,1)) when its screen ends, so the
 * owner is the unpaused handle with audio.  Its position follows the movie
 * frame timeline: open/goto/unpause seek the bkv cursor to frame / fps seconds
 * and anchor it on the wall clock; every Bink call while the movie plays tops
 * the ring up to (elapsed + 300 ms lead), bounded by the ring's free space.
 * Pause/close flush the queued PCM and drop ownership.  BinkSetVolume scales
 * the queued samples.  A movie with no audio track (or the header stub) stays
 * silent without touching the audio core. */
#define BINK_AUDIO_LEAD_MS 300u
#define BINK_AUDIO_CHUNK_FRAMES 2048
static int16_t g_bink_audio_tmp[BINK_AUDIO_CHUNK_FRAMES];
static bink_handle *g_bink_audio_owner;
static unsigned g_bink_audio_logs;   /* bounded diagnostics */
static unsigned g_bink_audio_seq;    /* BinkOpen counter */

static void bink_audio_drop_owner(void) {
  if (!g_bink_audio_owner) return;
  audio_guest_pcm_flush();          /* also waits for the mixer under the lock */
  audio_guest_pcm_pause(0);
  g_bink_audio_owner = 0;
}

static int bink_audio_ensure_open(int rate, int channels) {
  if (audio_guest_pcm_rate() == rate && audio_guest_pcm_channels() == channels)
    return 1;
  if (audio_guest_pcm_rate() != 0 || audio_guest_pcm_channels() != 0)
    audio_guest_pcm_close();
  if (audio_guest_pcm_open(rate, channels, 16) != 0) {
    srec_logf("bink audio: audio_guest_pcm_open(%d, %d, 16) failed "
              "(no audio device?)\n", rate, channels);
    return 0;
  }
  srec_logf("bink audio: guest-PCM feed open: %d Hz, %d ch, 16 bit\n",
            rate, channels);
  return 1;
}

/* Source byte offset of movie frame `frame` in the bkv audio track. */
static uint32_t bink_audio_frame_bytes(const bink_handle *h, int frame) {
  uint64_t pos;
  uint32_t block;
  if (!h || !h->audio_active || frame < 0) return 0;
  block = (uint32_t)h->audio_block;
  if (!block) return 0;
  pos = (uint64_t)frame * (uint64_t)h->audio_rate * block *
        (uint64_t)(h->audio_fps_den > 0 ? h->audio_fps_den : 1) /
        (uint64_t)(h->audio_fps_num > 0 ? h->audio_fps_num : 25);
  pos = (pos / block) * block;
  if (pos > (uint64_t)h->audio_total) pos = h->audio_total;
  return (uint32_t)pos;
}

/* Rewind the bkv audio cursor to the byte belonging to movie frame `frame`
 * (bkv_read_audio is sequential: rewind + skip) and anchor the clock there. */
static void bink_audio_seek(bink_handle *h, int frame) {
  uint32_t pos, rem;
  if (!h || !h->audio_active || !h->movie) return;
  pos = bink_audio_frame_bytes(h, frame);
  bkv_rewind_audio(h->movie);
  rem = pos;
  while (rem > 0) {
    int chunk = (int)(rem > (uint32_t)sizeof g_bink_audio_tmp
                          ? (uint32_t)sizeof g_bink_audio_tmp : rem);
    int got = bkv_read_audio(h->movie, g_bink_audio_tmp, chunk);
    if (got <= 0) break;
    rem -= (uint32_t)got;
  }
  h->audio_pos = pos - rem;
  h->audio_anchor_pos = h->audio_pos;
  h->audio_anchor_ns = bink_now_ns();
  h->audio_started = 1;
  h->audio_eof = 0;
}

static void bink_audio_service(bink_handle *h) {
  uint64_t now, elapsed, target, bps;
  uint32_t block;
  if (!h || !h->audio_active || !h->movie) return;
  if (h->paused) {
    if (g_bink_audio_owner == h) bink_audio_drop_owner();
    return;
  }
  block = (uint32_t)h->audio_block;
  if (!block || !h->audio_rate) { h->audio_active = 0; return; }
  /* Take over the feed: only one movie's audio plays at a time. */
  if (g_bink_audio_owner != h) {
    /* A newer movie that has already claimed the feed keeps it; an older
     * handle that is still unpaused for a moment cannot steal it back. */
    if (g_bink_audio_owner && !g_bink_audio_owner->paused &&
        g_bink_audio_owner->audio_seq > h->audio_seq)
      return;
    if (g_bink_audio_owner) {
      if (g_bink_audio_logs < 24u) {
        g_bink_audio_logs++;
        srec_logf("bink audio: hb=%x takes over the feed from hb=%x\n",
                  (unsigned)h->guest,
                  (unsigned)g_bink_audio_owner->guest);
      }
      bink_audio_drop_owner();
    }
    if (!bink_audio_ensure_open(h->audio_rate, h->audio_channels)) return;
    g_bink_audio_owner = h;
    bink_audio_seek(h, h->cur);
    if (g_bink_audio_logs < 24u) {
      g_bink_audio_logs++;
      srec_logf("bink audio: feed start hb=%x slot=%d frame=%d/%d "
                "pos=%u/%u vol=%d\n", (unsigned)h->guest, h->slot, h->cur,
                h->frames, (unsigned)h->audio_pos, (unsigned)h->audio_total,
                (int)h->audio_volume);
    }
  }
  if (!h->audio_started) {
    h->audio_started = 1;
    h->audio_anchor_pos = h->audio_pos;
    h->audio_anchor_ns = bink_now_ns();
  }
  if (h->audio_pos >= h->audio_total) return;
  now = bink_now_ns();
  if (now < h->audio_anchor_ns) now = h->audio_anchor_ns;
  elapsed = now - h->audio_anchor_ns;
  bps = (uint64_t)h->audio_rate * (uint64_t)block;    /* source bytes/s */
  target = (uint64_t)h->audio_anchor_pos +
           elapsed * bps / 1000000000ull +
           bps * (uint64_t)BINK_AUDIO_LEAD_MS / 1000ull;
  if (target > (uint64_t)h->audio_total) target = (uint64_t)h->audio_total;
  while ((uint64_t)h->audio_pos < target) {
    uint32_t want = (uint32_t)(target - h->audio_pos);
    int frames, space, got, have, acc, i;
    if (want > (uint32_t)sizeof g_bink_audio_tmp)
      want = (uint32_t)sizeof g_bink_audio_tmp;
    frames = (int)(want / block);
    if (frames <= 0) break;
    space = audio_guest_pcm_free_frames();
    if (space <= 0) break;
    if (frames > space) frames = space;
    if (frames > BINK_AUDIO_CHUNK_FRAMES) frames = BINK_AUDIO_CHUNK_FRAMES;
    got = bkv_read_audio(h->movie, g_bink_audio_tmp, frames * (int)block);
    if (got <= 0) { h->audio_eof = 1; break; }
    have = got / (int)block;
    if (have <= 0) break;
    if (h->audio_volume != 32768) {
      int32_t vol = h->audio_volume;
      if (vol < 0) vol = 0;
      if (vol > 32768) vol = 32768;
      for (i = 0; i < have * h->audio_channels; i++)
        g_bink_audio_tmp[i] =
            (int16_t)(((int32_t)g_bink_audio_tmp[i] * vol) >> 15);
    }
    acc = audio_guest_pcm_queue(g_bink_audio_tmp, have, 0);
    if (acc <= 0) break;
    h->audio_pos += (uint32_t)acc * block;
    h->audio_queued += (uint32_t)acc;
    if (acc < have) break;      /* ring filled between the checks: stop */
    if (got < frames * (int)block) { h->audio_eof = 1; break; }
  }
  if (h->audio_pos >= h->audio_total && !h->audio_eof) {
    h->audio_eof = 1;
    if (g_bink_audio_logs < 24u) {
      g_bink_audio_logs++;
      srec_logf("bink audio: hb=%x audio track fully queued (%u bytes, "
                "%u frames)\n", (unsigned)h->guest,
                (unsigned)h->audio_total, h->audio_queued);
    }
  }
}

/* BinkClose: stop the feed (flushing whatever is still queued) if this handle
 * owns it; a silent movie has nothing to release. */
static void bink_audio_release(bink_handle *h) {
  if (!h) return;
  if (g_bink_audio_owner == h) bink_audio_drop_owner();
  if (h->audio_active) {
    if (g_bink_audio_logs < 24u) {
      g_bink_audio_logs++;
      srec_logf("bink audio: stop hb=%x frame=%d/%d queued=%u/%u bytes\n",
                (unsigned)h->guest, h->cur, h->frames,
                (unsigned)h->audio_pos, (unsigned)h->audio_total);
    }
    h->audio_active = 0;
    h->audio_started = 0;
  }
}

static int clamp8(int v) { return v < 0 ? 0 : (v > 255 ? 255 : v); }

/* RGBA (the decoder's order: R,G,B,A) -> the Bink surface format, one row at
 * a time.  Returns bytes/pixel.  See the surface table above: the engine's
 * BINK_SURFACE32A (5) is B,G,R,A in memory. */
static void convert_row(const uint8_t *src, uint8_t *dst, int width,
                        uint32_t flags) {
  int surf = (int)(flags & 0xffu);
  for (int x = 0; x < width; x++) {
    int r = src[x * 4 + 0], g = src[x * 4 + 1], b = src[x * 4 + 2];
    int a = src[x * 4 + 3];
    switch (surf) {
      case BINK_SURF8P:
        /* Palettised 8-bit output is not used by the engine; write a grey
         * luminance byte so the buffer is still well-defined. */
        dst[x] = (uint8_t)((r * 77 + g * 150 + b * 29) >> 8);
        break;
      case BINK_SURF32:
      case BINK_SURF32A:          /* B,G,R,A -- the engine's surface 5 */
        dst[x * 4 + 0] = (uint8_t)b;
        dst[x * 4 + 1] = (uint8_t)g;
        dst[x * 4 + 2] = (uint8_t)r;
        dst[x * 4 + 3] = (uint8_t)a;
        break;
      case BINK_SURF32R:
      case BINK_SURF32RA:         /* R,G,B,A */
        dst[x * 4 + 0] = (uint8_t)r;
        dst[x * 4 + 1] = (uint8_t)g;
        dst[x * 4 + 2] = (uint8_t)b;
        dst[x * 4 + 3] = (uint8_t)a;
        break;
      case BINK_SURF24:
        dst[x * 3 + 0] = (uint8_t)b;
        dst[x * 3 + 1] = (uint8_t)g;
        dst[x * 3 + 2] = (uint8_t)r;
        break;
      case BINK_SURF24R:
        dst[x * 3 + 0] = (uint8_t)r;
        dst[x * 3 + 1] = (uint8_t)g;
        dst[x * 3 + 2] = (uint8_t)b;
        break;
      case BINK_SURF565: {
        uint16_t v = (uint16_t)(((r >> 3) << 11) | ((g >> 2) << 5) | (b >> 3));
        dst[x * 2 + 0] = (uint8_t)v;
        dst[x * 2 + 1] = (uint8_t)(v >> 8);
        break;
      }
      case BINK_SURF555: {
        uint16_t v = (uint16_t)(((r >> 3) << 10) | ((g >> 3) << 5) | (b >> 3));
        dst[x * 2 + 0] = (uint8_t)v;
        dst[x * 2 + 1] = (uint8_t)(v >> 8);
        break;
      }
      case BINK_SURF4444: {
        uint16_t v = (uint16_t)(((a >> 4) << 12) | ((r >> 4) << 8) |
                               ((g >> 4) << 4) | (b >> 4));
        dst[x * 2 + 0] = (uint8_t)v;
        dst[x * 2 + 1] = (uint8_t)(v >> 8);
        break;
      }
      case BINK_SURF5551: {
        uint16_t v = (uint16_t)((a >= 128 ? 0x8000 : 0) | ((r >> 3) << 10) |
                               ((g >> 3) << 5) | (b >> 3));
        dst[x * 2 + 0] = (uint8_t)v;
        dst[x * 2 + 1] = (uint8_t)(v >> 8);
        break;
      }
      default: {  /* unknown: most compatible guess is 32-bit BGRA */
        dst[x * 4 + 0] = (uint8_t)b;
        dst[x * 4 + 1] = (uint8_t)g;
        dst[x * 4 + 2] = (uint8_t)r;
        dst[x * 4 + 3] = (uint8_t)clamp8(a);
        break;
      }
    }
  }
}

static int bytes_per_pixel(uint32_t flags) {
  switch ((int)(flags & 0xffu)) {
    case BINK_SURF8P:
      return 1;
    case BINK_SURF24:
    case BINK_SURF24R:
      return 3;
    case BINK_SURF565:
    case BINK_SURF555:
    case BINK_SURF4444:
    case BINK_SURF5551:
      return 2;
    default:
      /* 32/32R/32A/32RA and the unsupported 655/664 fall back to the
       * default 4-byte BGRA writer in convert_row() (keep them in sync). */
      return 4;
  }
}

/* Human-readable surface name for the BinkCopyToBuffer log line. */
static const char *surface_name(uint32_t flags) {
  switch ((int)(flags & 0xffu)) {
    case BINK_SURF8P:    return "8P";
    case BINK_SURF24:    return "24/BGR";
    case BINK_SURF24R:   return "24R/RGB";
    case BINK_SURF32:    return "32/BGRx";
    case BINK_SURF32R:   return "32R/RGBx";
    case BINK_SURF32A:   return "32A/BGRA";
    case BINK_SURF32RA:  return "32RA/RGBA";
    case BINK_SURF4444:  return "4444";
    case BINK_SURF5551:  return "5551";
    case BINK_SURF555:   return "555";
    case BINK_SURF565:   return "565";
    case BINK_SURF655:   return "655";
    case BINK_SURF664:   return "664";
    default:             return "unknown->BGRA";
  }
}

/* --------------------------------------------------------------- the API */
static void shim_BinkOpen(cpu_t *c) {
  BINK_BEGIN(c);
  bink_note_call(0);
  uint32_t name_addr = BINK_ARG(c, 0);
  uint32_t flags = BINK_ARG(c, 1);
  char guest_path[512];
  char host_path[1024];
  bkv_movie *movie;
  const bkv_info *info;
  bink_handle *h = 0;
  uint32_t guest = 0;
  int slot = -1;
  int real = 0;

  (void)flags;
  g_str(c, name_addr, guest_path, sizeof guest_path);
  if (!win32_map_path_g(c, name_addr, host_path, sizeof host_path)) {
    g_shim_error = "BinkOpen: cannot map the guest path";
    srec_logf("bink shim: BinkOpen('%s') path mapping failed\n", guest_path);
    BINK_RET(c, 2, 0);
    return;
  }
  real = bink_use_real();
  if (real) {
    movie = bkv_open(host_path);
    if (movie) {
      srec_logf("bink-decode: sidecar resolved next to the .bik ('%s')\n",
                host_path);
    } else {
      char alt[1024];
      alt[0] = 0;
      if (bink_sidecar_from_data(host_path, alt, sizeof alt)) {
        movie = bkv_open(alt);
        if (movie) srec_logf("bink-decode: sidecar '%s'\n", alt);
      }
      if (!movie)
        srec_logf("bink-decode: no sidecar for '%s' (tried '%s', '%s')\n",
                  guest_path, host_path, alt[0] ? alt : "(no data dir)");
    }
    if (!movie && bkv_stub_open) {
      /* No transcode for this movie: keep the engine running on the
       * documented placeholder instead of failing BinkOpen (which makes the
       * engine throw at MTextureContainerBink.cpp:699). */
      real = 0;
      movie = bkv_stub_open(host_path);
      srec_logf("bink-decode: no .bkv for '%s' -> header-only stub\n",
                guest_path);
    }
  } else {
    movie = bkv_stub_open(host_path);
  }
  if (!movie) {
    g_shim_error = "BinkOpen: no transcoded .bkv next to the .bik";
    srec_logf("bink shim: BinkOpen('%s' -> '%s') failed (run "
              "port/video/tools/transcode.py on the .bik)\n",
              guest_path, host_path);
    BINK_RET(c, 2, 0);
    return;
  }
  info = mv_info(movie, real);

  for (int i = 0; i < BINK_MAX_HANDLES; i++)
    if (!g_bink[i].used) { slot = i; break; }
  if (slot < 0) {
    bkv_close(movie);
    g_shim_error = "BinkOpen: no free handle";
    srec_logf("bink shim: BinkOpen('%s') failed: no free handle (%d in use)\n",
              guest_path, BINK_MAX_HANDLES);
    BINK_RET(c, 2, 0);
    return;
  }

  guest = extthunk_guest_alloc(c, BINK_GUEST_BYTES, 16);
  if (!guest) {
    bkv_close(movie);
    g_shim_error = "BinkOpen: guest arena exhausted";
    BINK_RET(c, 2, 0);
    return;
  }
  g_fill(c, guest, BINK_GUEST_BYTES, 0);
  g_st32(c, guest + BINK_OFF_FRAMECOUNT, (uint32_t)info->frame_count);
  g_st32(c, guest + BINK_OFF_FRAMENUM, 0);
  g_st32(c, guest + BINK_OFF_WIDTH, (uint32_t)info->width);
  g_st32(c, guest + BINK_OFF_HEIGHT, (uint32_t)info->height);
  /* Bink 1's HBINK carries the frame size at +0/+4 as well, and that is the
   * pair BinkGetSummary() forwards to summary+0/+4 -- which is what
   * CTextureContainer_Video_Bink::OpenVideo (MSystem 0x1011A3A3) reads for
   * movie->Width/Height.  Verified against the shipped binkw32.dll:
   *   30014fe3  mov eax,[esi+0x14] ; 30014fe6 mov [ebx+0x14],eax
   *   30014fe9  mov ecx,[esi+0x18] ; 30014fec mov [ebx+0x18],ecx
   *   30015112  mov ecx,[esi]      ; 30015114 mov [ebx],ecx
   *   30015116  mov edx,[esi+4]    ; 30015119 mov [ebx+4],edx
   * Leaving +0/+4 zero was the reason the engine created a 1x1 video surface. */
  g_st32(c, guest + BINK_OFF_WIDTH_LO, (uint32_t)info->width);
  g_st32(c, guest + BINK_OFF_HEIGHT_LO, (uint32_t)info->height);
  g_st32(c, guest + BINK_OFF_FPSNUM, (uint32_t)info->fps_num);
  g_st32(c, guest + BINK_OFF_FPSDEN, (uint32_t)info->fps_den);
  g_st32(c, guest + BINK_OFF_MAGIC, (uint32_t)(slot + 1));

  h = &g_bink[slot];
  h->used = 1;
  h->movie = movie;
  h->guest = guest;
  h->width = info->width;
  h->height = info->height;
  h->frames = info->frame_count;
  h->cur = 0;
  h->fps = info->fps_den ? (float)info->fps_num / (float)info->fps_den : 24.0f;
  /* Frame pacing (2026-12-17, timing-agent): the engine's video pump
   * (MSystem BuildInto 0x1011AD70) uses BinkWait() as its ONLY playback clock:
   *   if (already_decoded_bit) { if (BinkWait(hb)) skip pass; }
   *   BinkDoFrame(hb); ... BinkNextFrame(hb); BinkCopyToBuffer(hb,...);
   * With BinkWait always 0 a 25/30 fps movie advanced once per rendered frame:
   * on the device the retail menu runs at 55-66 fps, so CONSPIRACY (402 f @ 25)
   * played in 7.3 s instead of 16.08 s and BLG (150 f @ 30) in 2.73 s instead of
   * 5.0 s - the user's "game runs 2x faster" report.  Our decoder is
   * synchronous, so BinkWait reproduces the real contract with a deadline:
   * BinkDoFrame stamps next_due_ns = now + 1/fps and BinkWait returns non-zero
   * (ms remaining) until that deadline; `paused` still reports busy (1).  The
   * first frame is decoded immediately because the pump's "frame decoded" bit
   * is clear after BinkOpen, so it calls BinkDoFrame without asking BinkWait. */
  h->next_due_ns = 0;
  h->have_presented = 0;
  h->rgba = 0;
  h->have_frame = 0;
  h->paused = 0;
  h->last_flags = 0xffffffffu;
  h->is_real = real;
  h->slot = slot;
  h->decoded_index = -1;
  h->copies = 0;
  h->last_hash = 0;
  h->last_distinct = 0;
  h->open_flags = flags;
  h->do_calls = h->next_calls = h->copy_calls = h->skipped_copies = 0;
  /* Bink movie audio (see the audio section above): every transcoded .bkv
   * audio track is 22050 Hz mono 16-bit PCM; a movie without a track (or a
   * stub fallback) has audio_active = 0 and stays silent. */
  h->audio_active = 0;
  h->audio_started = 0;
  h->audio_eof = 0;
  h->audio_rate = info->audio_rate;
  h->audio_channels = info->audio_channels;
  h->audio_block = 0;
  h->audio_fps_num = info->fps_num > 0 ? info->fps_num : 25;
  h->audio_fps_den = info->fps_den > 0 ? info->fps_den : 1;
  h->audio_total = info->audio_bytes;
  h->audio_pos = 0;
  h->audio_anchor_pos = 0;
  h->audio_anchor_ns = 0;
  h->audio_volume = 32768;
  h->audio_queued = 0;
  h->audio_seq = ++g_bink_audio_seq;
  if (real && info->has_audio && info->audio_bits == 16 &&
      info->audio_channels >= 1 && info->audio_channels <= 2 &&
      info->audio_rate >= 4000 && info->audio_bytes > 0) {
    h->audio_block = info->audio_channels * 2;
    h->audio_active = 1;
    if (g_bink_audio_logs < 24u) {
      g_bink_audio_logs++;
      srec_logf("bink audio: hb=%x slot=%d track %d Hz, %d ch, 16 bit, "
                "%u bytes\n", (unsigned)guest, slot, h->audio_rate,
                h->audio_channels, (unsigned)h->audio_total);
    }
  }

  srec_bink_video_ecx = c->ecx;
  srec_logf("bink shim: BinkOpen('%s') video_ecx=%x\n", guest_path,
            (unsigned)c->ecx);
  /* integer fps on purpose: the freestanding formatter has no %f, which is why
   * the older "%.1f fps" line printed "? fps" on both host and device.
   * hslot/guest identify the handle so a reopen can be told apart from the
   * first open (retail opens the same file twice, flags 0x104000 then 0x100000). */
  srec_logf("bink shim: BinkOpen('%s') -> %dx%d, %d frames, %d/%d fps "
            "decoder=%s hslot=%d hb=%x flags=%x binkskip=%d now_ms=%u\n",
            guest_path, h->width, h->height, h->frames, info->fps_num,
            info->fps_den, h->is_real ? "real" : "stub", slot,
            (unsigned)guest, (unsigned)flags, srec_bink_skip,
            (unsigned)(bink_now_ns() / 1000000ull));
  BINK_RET(c, 2, guest);
}

static void shim_BinkClose(cpu_t *c) {
  BINK_BEGIN(c);
  bink_note_call(1);
  bink_handle *h = handle_of(BINK_ARG(c, 0));
  if (h) {
    bink_audio_release(h);
    mv_close(h->movie, h->is_real);
    h->used = 0;
    h->movie = 0;
    h->rgba = 0;
    if (h->is_real)
      srec_logf("bink shim: BinkClose decoder=real last_frame=%d/%d "
                "copies=%u bytes_written=%u ret=%x now_ms=%u\n", h->decoded_index,
                h->frames, h->copies,
                (unsigned)(h->width * h->height * 4) * h->copies,
                (unsigned)srec_dbg_rd(c, c->esp),
                (unsigned)(bink_now_ns() / 1000000ull));
    else
      srec_logf("bink shim: BinkClose decoder=stub\n");
  }
  BINK_END(c, 1);
}

/* Registers of the engine's video-pump call, captured for the per-frame
 * driver (SREC_BINK_PUMP).  The pump runs on a nested dispatch, so this is the
 * only place where its live object/registers are visible. */
static uint32_t g_pump_pc, g_pump_ecx, g_pump_esi, g_pump_edi;
uint32_t srec_bink_video_ecx;   /* caller ecx at BinkOpen */
int srec_bink_capture(uint32_t *pc, uint32_t *ecx, uint32_t *esi,
                      uint32_t *edi) {
  if (g_pump_pc == 0u) return 0;
  *pc = g_pump_pc; *ecx = g_pump_ecx; *esi = g_pump_esi; *edi = g_pump_edi;
  return 1;
}

static void bink_log_callsite(cpu_t *c, const char *nm) {
  static int n;
  if (n < 20 || (n % 500) == 0)
    srec_logf("bink-site %s pc=%x ret=%x esp=%x\n", nm, (unsigned)c->pc,
              (unsigned)srec_dbg_rd(c, c->esp), (unsigned)c->esp);
  n++;
}

static void shim_BinkDoFrame(cpu_t *c) {
  BINK_BEGIN(c);
  bink_log_callsite(c, "DoFrame");
  if (g_pump_pc == 0u) {
    g_pump_pc = c->pc; g_pump_ecx = c->ecx; g_pump_esi = c->esi;
    g_pump_edi = c->edi;
    srec_logf("bink-pump-cap pc=%x ecx=%x esi=%x edi=%x\n",
              (unsigned)c->pc, (unsigned)c->ecx, (unsigned)c->esi,
              (unsigned)c->edi);
  }
  if (srec_bink_skip) {
    bink_handle *h = handle_of(BINK_ARG(c, 0));
    if (h) { h->cur = (h->frames > 0) ? h->frames - 1 : 0; if (bkv_decode_frame(h->movie, h->cur, &h->rgba) == 0) h->have_frame = 1; }
    srec_logf("bink-skip: DoFrame -> last frame %d/%d\n", h ? h->cur : -1, h ? h->frames : -1);
    BINK_END(c, 1);
    return;
  }
  bink_note_call(2);
  {
    static int n2;
    if (n2 < 8) srec_logf("bink-ret DoFrame ret=%x\n",
                          (unsigned)srec_dbg_rd(c, c->esp));
    n2++;
  }
  bink_handle *h = handle_of(BINK_ARG(c, 0));
  if (h) {
    int rc = 0;
    h->do_calls++;
    if (h->is_real && h->do_calls <= 3u)
      srec_logf("bink-decode: handle hb=%x hslot=%d do#%u idx=%d/%d "
                "flags=%x have=%d\n", (unsigned)h->guest, h->slot,
                h->do_calls, h->cur, h->frames, (unsigned)h->open_flags,
                h->have_frame);
    if (h->is_real) {
      const uint8_t *rgba = 0;
      /* BinkDoFrame decodes the frame BinkNextFrame selected.  Cache by index:
       * the engine may call DoFrame more than once per frame (e.g. after a
       * BinkGoto) and re-decoding a JPEG is not free. */
      if (!(h->have_frame && h->decoded_index == h->cur)) {
        rc = bkv_decode_frame(h->movie, h->cur, &rgba);
        if (rc == 0) {
          h->rgba = rgba;
          h->have_frame = 1;
          h->decoded_index = h->cur;
        } else {
          h->have_frame = 0;
          g_shim_error = "BinkDoFrame: real decode failed";
        }
      }
      {
        static unsigned n;
        if (n < 8 || (n % 30) == 0)
          srec_logf("bink-decode: DoFrame idx=%d/%d rc=%d ready=%d now_ms=%u\n",
                    h->cur, h->frames, rc, h->have_frame,
                    (unsigned)(bink_now_ns() / 1000000ull));
        n++;
      }
    } else if (mv_decode(h->movie, h->cur, &h->rgba, h->is_real) == 0) {
      h->have_frame = 1;
      h->decoded_index = h->cur;
    } else {
      h->have_frame = 0;
      g_shim_error = "BinkDoFrame: decode failed";
    }
    /* The engine's movie pump (MSystem f_msystem_118950) detects the end of a
     * movie by comparing HBINK.FrameNum (+0xc) with HBINK.Frames (+8) right
     * after BinkDoFrame: when the last frame was decoded (FrameNum == Frames)
     * it calls BinkPause(h,1) so the stage's "movie ended" transition fires.
     * Leaving +0xc at 0 made every one-shot menu movie "never end" (the stage
     * animations looped).  FrameNum is 1-based: the frame just decoded. */
    g_st32(c, h->guest + BINK_OFF_FRAMENUM, (uint32_t)(h->cur + 1));
    /* Frame clock: the frame just decoded/displayed is due to be replaced one
     * movie frame later.  Accumulate the deadline (+= 1/fps) so rounding does
     * not drift: the deadline grid stays on the wall clock and a short app
     * hitch (100-200 ms, e.g. texture loads during the intro) is caught up by
     * decoding the missed frames on the next polls - the movie keeps its total
     * duration (measured on the host: CONSPIRACY 17.1 s with a "far behind"
     * resync at >1 frame, 16.1 s once hitches catch up).  Only a long stall
     * (>= 2 s) resyncs to the wall clock instead of fast-forwarding through a
     * huge backlog. */
    {
      uint64_t now = bink_now_ns();
      uint64_t period = bink_frame_ns(h);
      h->next_due_ns += period;
      if (h->next_due_ns + 2000000000ull < now) h->next_due_ns = now + period;
    }
    bink_audio_service(h);
  }
  BINK_END(c, 1);
}

static void shim_BinkNextFrame(cpu_t *c) {
  BINK_BEGIN(c);
  bink_log_callsite(c, "NextFrame");
  if (srec_bink_skip) {
    bink_handle *h = handle_of(BINK_ARG(c, 0));
    if (h && h->frames > 0) h->cur = h->frames - 1;
    srec_logf("bink-skip: NextFrame -> %d\n", h ? h->cur : -1);
    BINK_END(c, 1);
    return;
  }
  bink_note_call(3);
  {
    static int n3;
    if (n3 < 8) srec_logf("bink-ret NextFrame ret=%x\n",
                          (unsigned)srec_dbg_rd(c, c->esp));
    n3++;
  }
  bink_handle *h = handle_of(BINK_ARG(c, 0));
  if (h) {
    int prev_cur = h->cur;
    h->cur = (h->cur + 1) % (h->frames > 0 ? h->frames : 1);
    g_st32(c, h->guest + BINK_OFF_FRAMENUM, (uint32_t)(h->cur + 1));
    h->next_calls++;
    if (h->is_real && h->next_calls <= 3u)
      srec_logf("bink-decode: handle hb=%x hslot=%d next#%u -> idx=%d/%d "
                "flags=%x\n", (unsigned)h->guest, h->slot, h->next_calls,
                h->cur, h->frames, (unsigned)h->open_flags);
    if (h->is_real) {
      static unsigned n;
      if (n < 8 || (n % 30) == 0)
        srec_logf("bink-decode: NextFrame -> idx=%d/%d\n", h->cur, h->frames);
      n++;
    }
    /* A movie that wraps back to frame 0 (loop) restarts its audio there. */
    if (h->audio_active && h->cur == 0 && prev_cur != 0 &&
        g_bink_audio_owner == h)
      bink_audio_seek(h, 0);
    bink_audio_service(h);
  }
  BINK_END(c, 1);
}

static void shim_BinkWait(cpu_t *c) {
  BINK_BEGIN(c);
  bink_note_call(4);
  {
    static int n4;
    if (n4 < 8) srec_logf("bink-ret Wait ret=%x\n",
                          (unsigned)srec_dbg_rd(c, c->esp));
    n4++;
  }
  bink_handle *h = handle_of(BINK_ARG(c, 0));
  if (h) bink_audio_service(h);
  /* Real Bink contract: milliseconds until the current frame is ready, 0 when
   * it can be decoded now.  The engine's pump (0x1011AE46) only tests eax != 0
   * and skips DoFrame/NextFrame for this pass; it still renders and calls the
   * pump again next frame, so a non-zero return paces the movie to its fps
   * instead of parking anything.  (The old "pacing parked the intro" note was
   * from the 2026-11-29 native-Bink frame-limiter experiment, not from this
   * engine pump; verified on the host after this change: CONSPIRACY 16.1 s,
   * BLG 5.0 s.)  A paused handle (auto-pause on the last frame, 0x1011AE89)
   * stays busy, as before. */
  if (h && !h->paused) {
    uint64_t now = bink_now_ns();
    if (h->next_due_ns > now) {
      uint64_t rem = (h->next_due_ns - now + 999999ull) / 1000000ull;
      uint32_t busy = (uint32_t)(rem > 1000ull ? 1000ull : rem);
      {
        static unsigned nw;
        if (nw < 12u)
          srec_logf("bink-pace: Wait hb=%x busy=%u ms (due_ms=%u now_ms=%u)\n",
                    (unsigned)h->guest, (unsigned)busy,
                    (unsigned)(h->next_due_ns / 1000000ull),
                    (unsigned)(now / 1000000ull));
        nw++;
      }
      BINK_RET(c, 1, busy ? busy : 1u);
      return;
    }
    {
      static unsigned nr;
      if (nr < 8u)
        srec_logf("bink-pace: Wait hb=%x ready (idx=%d/%d now_ms=%u)\n",
                  (unsigned)h->guest, h->cur, h->frames,
                  (unsigned)(now / 1000000ull));
      nr++;
    }
  }
  BINK_RET(c, 1, (h && h->paused) ? 1u : 0u);
}

static void shim_BinkGoto(cpu_t *c) {
  BINK_BEGIN(c);
  bink_note_call(5);
  bink_handle *h = handle_of(BINK_ARG(c, 0));
  uint32_t frame = BINK_ARG(c, 1);
  if (h && h->frames > 0) {
    int from = h->cur;
    h->cur = (int)(frame % (uint32_t)h->frames);
    g_st32(c, h->guest + BINK_OFF_FRAMENUM, (uint32_t)(h->cur + 1));
    h->have_frame = 0;
    h->next_due_ns = 0;   /* the sought frame is due immediately */
    /* Seek the movie audio to the same frame; the clock re-anchors there. */
    if (h->audio_active && g_bink_audio_owner == h)
      bink_audio_seek(h, h->cur);
    srec_logf("bink-decode: Goto hb=%x hslot=%d %d -> %d/%d flags=%x "
              "now_ms=%u\n",
              (unsigned)h->guest, h->slot, from, h->cur, h->frames,
              (unsigned)h->open_flags,
              (unsigned)(bink_now_ns() / 1000000ull));
  }
  BINK_END(c, 3);
}

static void shim_BinkPause(cpu_t *c) {
  BINK_BEGIN(c);
  bink_note_call(6);
  bink_handle *h = handle_of(BINK_ARG(c, 0));
  int paused = (int)BINK_ARG(c, 1);
  if (h) h->paused = paused;
  /* BinkPause(h,1) stops the movie's audio too (end of movie / paused
   * screen); on unpause the next Bink call re-claims the feed at h->cur. */
  if (h && paused && g_bink_audio_owner == h) bink_audio_drop_owner();
  /* The pump auto-pauses a one-shot movie when its last frame was decoded
   * (0x1011AE86: BinkPause(h,1) right after FrameNum == Frames); this line
   * marks the moment the movie reached its end, so open->pause gives the
   * effective playback duration.  The resume path also calls Pause(h, bit2). */
  if (h)
    srec_logf("bink-pace: Pause hb=%x paused=%d cur=%d/%d now_ms=%u\n",
              (unsigned)h->guest, paused, h->cur, h->frames,
              (unsigned)(bink_now_ns() / 1000000ull));
  BINK_RET(c, 2, (h && paused) ? 1u : 0u);
}

static void shim_BinkCopyToBuffer(cpu_t *c) {
  bink_log_callsite(c, "CopyToBuffer");
  BINK_BEGIN(c);
  bink_note_call(7);
  uint32_t hbink = BINK_ARG(c, 0);
  uint32_t dest = BINK_ARG(c, 1);
  uint32_t destpitch = BINK_ARG(c, 2);
  uint32_t destheight = BINK_ARG(c, 3);
  uint32_t destx = BINK_ARG(c, 4);
  uint32_t desty = BINK_ARG(c, 5);
  uint32_t flags = BINK_ARG(c, 6);
  bink_handle *h = handle_of(hbink);
  if (h) bink_audio_service(h);
  if (h) {
    h->copy_calls++;
    /* The reopen bug would look exactly like this: a valid handle whose
     * BinkCopyToBuffer runs before any successful BinkDoFrame.  Report it
     * instead of silently doing nothing (that was invisible in the old log). */
    if (!(h->have_frame && h->rgba) && h->skipped_copies < 3u) {
      h->skipped_copies++;
      srec_logf("bink-decode: copy SKIPPED (no decoded frame) hb=%x "
                "hslot=%d call#%u idx=%d/%d flags=%x\n",
                (unsigned)hbink, h->slot, h->copy_calls, h->cur, h->frames,
                (unsigned)h->open_flags);
    }
  }

  /* Log-only plausibility gate: this is the 2D surface-blit boundary.  A wrong
   * field offset/object upstream used to reach the copy silently (the round
   * that added this file logged h=0x1F2C14A4/pitch=0x2226B065 from a CImage
   * pointer that was really the pixel buffer).  See win32/include/surface_gate.h. */
  srec_sg_copy("bink:BinkCopyToBuffer", c->pc, dest, destpitch,
               destheight, (unsigned)bytes_per_pixel(flags), flags);
  if (!h) srec_sg_buffer("bink:BinkCopyToBuffer/hbink", c->pc, hbink);

  if (h && h->have_frame && h->rgba) {
    int bpp = bytes_per_pixel(flags);
    int rows = h->height;
    if (desty < destheight) {
      int fit = (int)(destheight - desty);
      if (rows > fit) rows = fit;
    } else {
      rows = 0;
    }
    if (h->last_flags != flags) {
      srec_logf("bink shim: BinkCopyToBuffer flags=0x%x (surface %d %s, %d bpp), "
                "dest h=%u pitch=%u (w=%u) at (%u,%u)\n",
                (unsigned)flags, (int)(flags & 0xff), surface_name(flags), bpp,
                (unsigned)destheight, (unsigned)destpitch,
                (unsigned)(bpp ? destpitch / (unsigned)bpp : 0u),
                (unsigned)destx, (unsigned)desty);
      h->last_flags = flags;
    }
    for (int y = 0; y < rows; y++) {
      uint32_t so = (uint32_t)y * (uint32_t)h->width * 4u;
      uint32_t dofs = (desty + (uint32_t)y) * destpitch +
                      destx * (uint32_t)bpp;
      {
        uint32_t need = (uint32_t)h->width * (uint32_t)bpp;
        if (dofs > c->mem_size) break;
        if (dofs + need > c->mem_size) need = c->mem_size - dofs;
        if (need) convert_row(h->rgba + so, c->mem + dest + dofs,
                              (int)(need / (uint32_t)bpp), flags);
      }
    }
    h->have_presented = 1;
    h->copies++;
    if (h->is_real) {
      /* Proof that the destination surface got real pixels: FNV hash plus the
       * number of distinct byte values over exactly the rectangle written.
       * A decoded frame has hundreds of distinct values and the hash changes
       * as the movie advances; a constant/flat surface has 1-2. */
      uint32_t hash = 0, bytes = 0;
      int distinct = 0;
      bink_surface_stats(c, dest, destpitch, bpp, h->width, rows, destx,
                         desty, &hash, &distinct, &bytes);
      if (h->copies <= 5u || (h->copies % 30u) == 0u || hash != h->last_hash)
        srec_logf("bink-decode: copy #%u hb=%x frame=%d hash=%08x "
                  "distinct=%d bytes=%u hs=%d%s\n",
                  h->copies, (unsigned)hbink, h->decoded_index,
                  (unsigned)hash, distinct, (unsigned)bytes, h->slot,
                  (hash == h->last_hash) ? " (same)" : " CHANGED");
      h->last_hash = hash;
      h->last_distinct = distinct;
      if (h->copies <= 3u || (h->copies % 100u) == 0u)
        bink_dump_copy(c, dest, destpitch, bpp, h->width, rows, destx, desty,
                       h->slot, h->decoded_index, h->copies);
    } else {
      /* Measured "the picture changes" signal for the stub path
       * (docs/evidence/video_decode.md): a cheap sum over the copied rows,
       * logged every 30 copies so a repeated frame is visible. */
      static unsigned copies;
      static uint32_t last_sum;
      uint32_t sum = 0u;
      int sy;
      for (sy = 0; sy < rows; sy++) {
        uint32_t dofs = (desty + (uint32_t)sy) * destpitch +
                        destx * (uint32_t)bpp;
        uint32_t need = (uint32_t)h->width * (uint32_t)bpp;
        uint32_t i;
        if (dofs > c->mem_size) break;
        if (dofs + need > c->mem_size) need = c->mem_size - dofs;
        for (i = 0; i + 3u < need; i += 64u)
          sum = sum * 31u + *(uint32_t *)(c->mem + dest + dofs + i) +
                (uint32_t)destx;
      }
      copies++;
      if ((copies % 30u) == 1u || sum != last_sum) {
        srec_logf("bink shim: copy checksum #%u = 0x%08x (delta %s)\n",
                  copies, (unsigned)sum,
                  (sum == last_sum) ? "none" : "CHANGED");
        last_sum = sum;
      }
      if (srec_bink_dump_dir[0] &&
          (h->copies <= 3u || (h->copies % 100u) == 0u))
        bink_dump_copy(c, dest, destpitch, bpp, h->width, rows, destx, desty,
                       h->slot, h->decoded_index, h->copies);
    }
  }
  BINK_END(c, 7);
}

static void shim_BinkGetSummary(cpu_t *c) {
  BINK_BEGIN(c);
  bink_note_call(8);
  uint32_t hbink = BINK_ARG(c, 0);
  uint32_t summary = BINK_ARG(c, 1);
  bink_handle *h = handle_of(hbink);
  /* Bink 1 clears 0x7c bytes and then fills fields; the offsets copied below
   * are the ones the shipped binkw32.dll writes (see the file header). */
  if (summary) {
    g_fill(c, summary, BINK_SUMMARY_BYTES, 0);
    if (h) {
      double fps = (double)h->fps;
      /* summary+0/+4 are the fields the engine actually reads (OpenVideo
       * 0x1011A3A3 -> movie->Width/Height).  The shipped DLL fills them from
       * HBINK+0/+4; the shim used to leave them zero, which made every video
       * surface pow2(0)=1 x pow2(0)=1 with a 4-byte pitch. */
      g_st32(c, summary + 0x00, (uint32_t)h->width);
      g_st32(c, summary + 0x04, (uint32_t)h->height);
      g_st32(c, summary + 0x0c, (uint32_t)(fps * 1000.0));  /* frame rate x1000 */
      g_st32(c, summary + 0x10, 1000u);                     /* ... / divider    */
      g_st32(c, summary + 0x14, (uint32_t)h->width);
      g_st32(c, summary + 0x18, (uint32_t)h->height);
      /* +0x1c is HBINK+0x2b8 in the shipped DLL (not used by the engine);
       * +0x20 is TotalFrames = HBINK+8 (30015013: mov eax,[esi+8] -> [ebx+0x20]). */
      g_st32(c, summary + 0x20, (uint32_t)h->frames);
    }
  }
  BINK_END(c, 2);
}

/* Audio entry points.  The movie audio itself is played by the guest-PCM feed
 * above (BinkOpen/BinkOpenDirectSound/BinkSetSoundSystem/BinkSetVolume and the
 * per-frame Bink calls do the work); these entry points only record the volume
 * and report success so the engine's sound setup completes.  Logged bounded. */
static int g_audio_calls;
static void shim_audio_note(const char *what, uint32_t a0, uint32_t a1) {
  bink_note_call(9);
  if (g_audio_calls < 12)
    srec_logf("bink shim: %s(0x%x, 0x%x) -> ok (Bink audio -> guest-PCM feed)\n", what,
              (unsigned)a0, (unsigned)a1);
  g_audio_calls++;
}

static void shim_BinkSetVolume(cpu_t *c) {
  BINK_BEGIN(c);
  bink_handle *h = handle_of(BINK_ARG(c, 0));
  int32_t vol = (int32_t)BINK_ARG(c, 2);
  if (vol < 0) vol = 0;
  if (vol > 32768) vol = 32768;
  if (h) h->audio_volume = vol;
  bink_note_call(9);
  if (g_audio_calls < 12)
    srec_logf("bink shim: BinkSetVolume(hb=0x%x, track=%u, vol=%d) -> ok "
              "(Bink audio -> guest-PCM feed)\n", (unsigned)BINK_ARG(c, 0),
              (unsigned)BINK_ARG(c, 1), (int)vol);
  g_audio_calls++;
  BINK_END(c, 3);
}

static void shim_BinkSetSoundTrack(cpu_t *c) {
  BINK_BEGIN(c);
  shim_audio_note("BinkSetSoundTrack", BINK_ARG(c, 0), BINK_ARG(c, 1));
  BINK_END(c, 2);
}
static void shim_BinkSetSoundSystem(cpu_t *c) {
  BINK_BEGIN(c);
  shim_audio_note("BinkSetSoundSystem", BINK_ARG(c, 0), BINK_ARG(c, 1));
  BINK_RET(c, 2, 1u);      /* "installed": win_bink feeds the movie audio itself */
}
static void shim_BinkOpenDirectSound(cpu_t *c) {
  BINK_BEGIN(c);
  shim_audio_note("BinkOpenDirectSound", BINK_ARG(c, 0), 0u);
  BINK_RET(c, 1, 1u);
}
static void shim_BinkSetIO(cpu_t *c) {
  BINK_BEGIN(c);
  shim_audio_note("BinkSetIO", BINK_ARG(c, 0), 0u);
  BINK_END(c, 1);
}
static void shim_RADTimerRead(cpu_t *c) {
  BINK_BEGIN(c);
  if (!g_timer_started) { g_timer_zero = (uint32_t)os_tick_ms(); g_timer_started = 1; }
  BINK_RET(c, 0, (uint32_t)os_tick_ms() - g_timer_zero);
}

/* -------------------------------------------------- import override table */
typedef struct bink_import {
  const char *name;       /* undecorated name the guest imports       */
  void (*fn)(cpu_t *);
} bink_import;

static const bink_import g_imports[] = {
  { "BinkOpen", shim_BinkOpen },
  { "BinkClose", shim_BinkClose },
  { "BinkDoFrame", shim_BinkDoFrame },
  { "BinkNextFrame", shim_BinkNextFrame },
  { "BinkWait", shim_BinkWait },
  { "BinkGoto", shim_BinkGoto },
  { "BinkPause", shim_BinkPause },
  { "BinkCopyToBuffer", shim_BinkCopyToBuffer },
  { "BinkGetSummary", shim_BinkGetSummary },
  { "BinkSetVolume", shim_BinkSetVolume },
  { "BinkSetSoundTrack", shim_BinkSetSoundTrack },
  { "BinkSetSoundSystem", shim_BinkSetSoundSystem },
  { "BinkOpenDirectSound", shim_BinkOpenDirectSound },
  { "BinkSetIO", shim_BinkSetIO },
  { "RADTimerRead", shim_RADTimerRead },
};

static int same_stem(const char *a, const char *b) {
  while (*a && *b) {
    char ca = (*a >= 'A' && *a <= 'Z') ? (char)(*a + 32) : *a;
    char cb = (*b >= 'A' && *b <= 'Z') ? (char)(*b + 32) : *b;
    if (ca != cb) return 0;
    a++; b++;
  }
  return *a == 0 && *b == 0;
}

int win_binkw32_override_import(const char *dll, const char *name,
                                uint32_t ordinal, uint32_t *out_guest_thunk) {
  (void)ordinal;
#if SREC_NO_BINK_SHIM
  /* Host-only experiment (build_fast.py SREC_NO_BINK_SHIM=1): leave every
   * binkw32 import to the recompiled original decoder, exactly like the APK
   * build (which does not link this file at all).  That is what makes a host
   * run reproduce the device's Bink path. */
  {
    static int once;
    if (!once) { once = 1; srec_logf("bink shim: DISABLED at build time "
                                     "(SREC_NO_BINK_SHIM) - imports bind to the "
                                     "recompiled binkw32 decoder\n"); }
  }
  (void)dll; (void)name; (void)out_guest_thunk;
  return 0;
#endif
  if (!dll || !name) return 0;
  if (!(same_stem(dll, "binkw32") || same_stem(dll, "binkw32.dll"))) return 0;
  for (unsigned i = 0; i < sizeof g_imports / sizeof g_imports[0]; i++) {
    char reg[EXTTHUNK_NAME_MAX];
    uint32_t addr;
    const char *p = name;
    unsigned k = 0;
    /* names arrive decorated ("_BinkOpen@8") or plain */
    if (*p == '_') p++;
    while (p[k] && p[k] != '@' && k + 8 < sizeof reg) { reg[k] = p[k]; k++; }
    reg[k] = 0;
    if (!same_stem(reg, g_imports[i].name)) continue;
    {
      /* unique registration name per entry point */
      char tagged[EXTTHUNK_NAME_MAX];
      unsigned n = 0;
      const char *pre = "binkw32:";
      while (*pre && n + 1 < sizeof tagged) tagged[n++] = *pre++;
      for (unsigned j = 0; reg[j] && n + 1 < sizeof tagged; j++) tagged[n++] = reg[j];
      tagged[n] = 0;
      addr = extthunk_register(tagged, g_imports[i].fn);
    }
    if (!addr) {
      g_shim_error = "extthunk unavailable (srec patch missing?)";
      return 0;
    }
    if (out_guest_thunk) *out_guest_thunk = addr;
    g_shim_imports++;
    srec_logf("bink shim: %s -> guest 0x%x\n", g_imports[i].name, (unsigned)addr);
    return 1;
  }
  return 0;
}

int win_bink_shim_imports(void) { return g_shim_imports; }
const char *win_bink_shim_error(void) { return g_shim_error; }
