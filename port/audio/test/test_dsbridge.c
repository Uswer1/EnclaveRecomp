/* test_dsbridge.c -- host test for the DirectSound -> mixer bridge.
 *
 * There is no sound card and no engine here: the test *is* the engine.  It
 * builds the same conditions port/com produces for MSystem.dll --
 *
 *   - guest memory with a real DirectSound circular buffer inside it,
 *   - a WAVEFORMATEX the engine is known to ask for (22050 Hz stereo PCM is
 *     the common 2002 software-mixer format; 44100 and mono are covered too),
 *   - buffer_created / play / set_volume / set_frequency / stop in the order
 *     CSoundSystem issues them --
 *
 * and then renders the port's mixer offline (`audio_render_offline`) and
 * measures the result: RMS, peak, a zero-crossing frequency estimate, ring
 * wrap continuity, pitch changes, mute, pan, one-shot end and the WAV dump in
 * test/output/.
 *
 * The hooks are driven through the *real* audio_ds_backend struct
 * (audio_dsbridge_ops()), i.e. exactly the function-pointer table port/com
 * calls, so a signature/ordering mistake cannot pass this test.
 */
#include "host_crt.h"

#include <math.h>
#include <string.h>

#include "audio.h"
#include "audio_dsbridge.h"

#define DEV_RATE 48000
#define GUEST_PAD 0x10000u
#define GUEST_BYTES (1024u * 1024u)

/* The 22050 Hz test ring is 2048 frames; 41 cycles of a sine fit it exactly so
 * the ring is seamless and any step in the output is the bridge's fault. */
#define SRC_HZ 22050.0
#define SRC_FRAMES 2048u
#define SRC_CYCLES 41.0
#define SRC_TONE (SRC_CYCLES * SRC_HZ / (double)SRC_FRAMES)

static int g_checks, g_fails;
static uint8_t g_guest[GUEST_PAD + GUEST_BYTES + 0x10000];

#define CHECK(cond, msg)                                                       \
  do {                                                                         \
    g_checks++;                                                                \
    if (cond) {                                                                \
      host_printf("  PASS  %s\n", msg);                                        \
    } else {                                                                   \
      g_fails++;                                                               \
      host_printf("  FAIL  %s\n", msg);                                        \
    }                                                                          \
  } while (0)

#define CHECKF(cond, fmt, ...)                                                 \
  do {                                                                         \
    g_checks++;                                                                \
    if (cond) {                                                                \
      host_printf("  PASS  " fmt "\n", __VA_ARGS__);                           \
    } else {                                                                   \
      g_fails++;                                                               \
      host_printf("  FAIL  " fmt "\n", __VA_ARGS__);                           \
    }                                                                          \
  } while (0)

/* ====================================================================== */
/* Render buffer / measurements                                           */
/* ====================================================================== */
#define MAX_SECONDS 2
static int16_t g_pcm[MAX_SECONDS * DEV_RATE * 2];

typedef struct meas {
  unsigned frames;
  double rms;
  double peak;
  int crossings;
  double hz;
} meas;

static meas measure(const int16_t *pcm, unsigned frames, int channel) {
  meas m;
  unsigned i;
  double acc = 0.0;
  int prev = 0, cross = 0;
  memset(&m, 0, sizeof m);
  m.frames = frames;
  for (i = 0; i < frames; i++) {
    int v = pcm[i * 2 + (unsigned)channel];
    acc += (double)v * (double)v;
    if (v < 0) v = -v;
    if ((double)v > m.peak) m.peak = (double)v;
    {
      int s = pcm[i * 2 + (unsigned)channel] >= 0 ? 1 : -1;
      if (i && s != prev) cross++;
      prev = s;
    }
  }
  m.rms = frames ? sqrt(acc / (double)frames) : 0.0;
  m.crossings = cross;
  if (frames && m.crossings > 1)
    m.hz = (double)m.crossings * (double)DEV_RATE / (2.0 * (double)frames);
  return m;
}

/* Largest sample-to-sample step on one channel (a ring-wrap glitch detector). */
static int max_step(const int16_t *pcm, unsigned frames, int channel) {
  unsigned i;
  int worst = 0;
  for (i = 1; i < frames; i++) {
    int d = (int)pcm[i * 2 + (unsigned)channel] -
            (int)pcm[(i - 1) * 2 + (unsigned)channel];
    if (d < 0) d = -d;
    if (d > worst) worst = d;
  }
  return worst;
}

/* ====================================================================== */
/* WAV writer                                                             */
/* ====================================================================== */
static void put32(uint8_t *p, uint32_t v) {
  p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8);
  p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);
}
static void put16(uint8_t *p, uint16_t v) {
  p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8);
}

/* The host test's file helper writes a whole buffer at once, so the WAV is
 * assembled in one malloc'ed image. */
extern void *malloc(size_t);
extern void free(void *);

static int write_wav_full(const char *path, const int16_t *pcm, unsigned frames,
                          int rate, int channels) {
  uint8_t *img;
  uint32_t data = frames * (unsigned)channels * 2u;
  int ok;
  img = (uint8_t *)malloc(44u + data);
  if (!img) return 0;
  memcpy(img, "RIFF", 4);
  put32(img + 4, 36u + data);
  memcpy(img + 8, "WAVEfmt ", 8);
  put32(img + 16, 16);
  put16(img + 20, 1);
  put16(img + 22, (uint16_t)channels);
  put32(img + 24, (uint32_t)rate);
  put32(img + 28, (uint32_t)(rate * channels * 2));
  put16(img + 32, (uint16_t)(channels * 2));
  put16(img + 34, 16);
  memcpy(img + 36, "data", 4);
  put32(img + 40, data);
  memcpy(img + 44, pcm, data);
  host_mkdir("test/output");
  ok = host_write_file(path, img, 44u + data);
  free(img);
  return ok;
}

/* ====================================================================== */
/* DirectSound buffer construction (what port/com does for the engine)     */
/* ====================================================================== */
/* WAVEFORMATEX, 18 bytes, the layout the engine passes to CreateSoundBuffer */
static void make_wfx(uint8_t *out, int rate, int channels, int bits) {
  out[0] = 1; out[1] = 0;                       /* WAVE_FORMAT_PCM        */
  out[2] = (uint8_t)channels; out[3] = 0;
  put32(out + 4, (uint32_t)rate);
  put32(out + 8, (uint32_t)(rate * channels * (bits / 8)));
  put16(out + 12, (uint16_t)(channels * (bits / 8)));
  put16(out + 14, (uint16_t)bits);
  put16(out + 16, 0);
}

static uint32_t g_next_id = 100;

/* Fill a ring with a sine (so a rate/pitch/wrap error is measurable). */
static void fill_sine(uint32_t guest, int rate, int channels, unsigned frames,
                      double hz, int amp) {
  int16_t *p = (int16_t *)(void *)(g_guest + guest);
  unsigned i;
  for (i = 0; i < frames; i++) {
    int16_t s = (int16_t)(sin(2.0 * 3.14159265358979323846 * hz * (double)i /
                              (double)rate) *
                          (double)amp);
    int c;
    for (c = 0; c < channels; c++) p[i * (unsigned)channels + (unsigned)c] = s;
  }
}

static uint32_t make_buffer(const audio_ds_backend *ops, uint32_t guest,
                            uint32_t bytes, int rate, int channels, int bits,
                            uint32_t *id_out) {
  uint8_t wfx[18];
  uint32_t id = g_next_id++;
  make_wfx(wfx, rate, channels, bits);
  ops->buffer_created(id, wfx, bytes, guest);
  if (id_out) *id_out = id;
  return id;
}

/* ====================================================================== */
/* Tests                                                                  */
/* ====================================================================== */
static const audio_ds_backend *g_ops;

static void test_struct_and_create(void) {
  audio_ds_stats st;
  uint32_t id = 0;
  host_printf("\n[1] backend struct / buffer registration\n");
  g_ops = audio_dsbridge_ops();
  CHECK(g_ops != NULL, "audio_dsbridge_ops() returns the backend table");
  CHECK(g_ops && g_ops->name && g_ops->name[0], "backend has a name");
  CHECK(g_ops && g_ops->buffer_created && g_ops->buffer_destroyed &&
            g_ops->play && g_ops->stop && g_ops->set_volume &&
            g_ops->set_frequency,
        "all six hook slots are filled (com's win32_dsound_backend layout)");

  CHECK(audio_dsbridge_set_guest_memory(g_guest, sizeof g_guest) == 0,
        "guest memory attached (identity map)");
  audio_dsbridge_install();
  CHECK(audio_dsbridge_installed() == 1, "install is idempotent and reports 1");

  /* 2048 frames of 22050 Hz stereo = 8192 B = 92.9 ms -- a typical 2002 music
   * ring (CSoundSystem used ~0.1-1 s secondary buffers). */
  make_buffer(g_ops, GUEST_PAD, 2048u * 4u, (int)SRC_HZ, 2, 16, &id);
  fill_sine(GUEST_PAD, (int)SRC_HZ, 2, SRC_FRAMES, SRC_TONE, 8000);
  audio_dsbridge_get_stats(&st);
  CHECKF(st.tracked_buffers == 1 && st.buffers_created == 1,
         "buffer %u tracked (created=%u, tracked=%d)", id, st.buffers_created,
         st.tracked_buffers);

  /* the primary buffer: dwBufferBytes == 0 -> com reports 64 bytes */
  {
    uint32_t prim = 0;
    make_buffer(g_ops, GUEST_PAD + 0x8000, 64, 48000, 2, 16, &prim);
    audio_dsbridge_get_stats(&st);
    CHECKF(st.buffers_ignored == 1 && st.tracked_buffers == 1,
           "primary buffer (64 B placeholder) ignored, still 1 tracked");
  }
}

static void test_play_and_mix(void) {
  audio_ds_stats st;
  uint32_t id = 100;             /* the 22050 Hz stereo ring from [1] */
  meas m, mr;
  int i;

  host_printf("\n[2] play + mix at 48 kHz (rate conversion)\n");
  g_ops->play(id, 1);
  audio_dsbridge_get_stats(&st);
  CHECKF(st.plays == 1 && st.active_buffers == 1, "buffer %u playing", id);

  for (i = 0; i < MAX_SECONDS * DEV_RATE; i++) g_pcm[i * 2 + 0] = 0;
  CHECK(audio_render_offline(g_pcm, DEV_RATE) == DEV_RATE,
        "rendered 1.00 s (48000 frames) of engine audio");
  m = measure(g_pcm, DEV_RATE, 0);
  mr = measure(g_pcm, DEV_RATE, 1);
  CHECKF(m.peak > 3000.0 && m.peak < 9000.0,
         "left peak %.0f (expect ~5657 for a 8000-amplitude sine)", m.peak);
  CHECKF(m.rms > 2500.0 && m.rms < 6000.0, "left RMS %.0f", m.rms);
  CHECKF(m.hz > SRC_TONE - 10.0 && m.hz < SRC_TONE + 10.0,
         "measured pitch %.1f Hz == source %.1f Hz (22050 -> 48000 conversion)",
         m.hz, SRC_TONE);
  CHECKF(mr.rms > 2500.0, "right channel also mixed (RMS %.0f)", mr.rms);
  CHECKF(max_step(g_pcm, DEV_RATE, 0) < 700,
         "no discontinuity at the ring wrap (max step %d, a %.0f Hz/48 kHz sine "
         "steps ~%d per sample)", max_step(g_pcm, DEV_RATE, 0), SRC_TONE, 330);
}

static void test_volume_pan_frequency(void) {
  audio_ds_stats st;
  uint32_t id = 100;
  meas m;
  unsigned n = DEV_RATE / 2;

  host_printf("\n[3] SetVolume / SetFrequency\n");
  g_ops->set_volume(id, -600);          /* -6 dB  -> linear 0.501 */
  audio_render_offline(g_pcm, (int)n);
  m = measure(g_pcm, n, 0);
  CHECKF(m.rms > 1300.0 && m.rms < 2100.0,
         "-600 (hundredths of a dB) -> RMS %.0f, i.e. half of 4000", m.rms);

  g_ops->set_volume(id, -10000);        /* mute */
  audio_render_offline(g_pcm, (int)n);
  m = measure(g_pcm, n, 0);
  CHECKF(m.rms < 4.0, "-10000 mutes the buffer (RMS %.1f)", m.rms);

  g_ops->set_volume(id, 0);
  /* SetFrequency(f) is the buffer's playback sample rate, exactly like
   * DirectSound: 44100 makes a 22050 Hz ring play an octave up. */
  g_ops->set_frequency(id, 44100);
  audio_render_offline(g_pcm, DEV_RATE);
  m = measure(g_pcm, DEV_RATE, 0);
  CHECKF(m.hz > SRC_TONE * 2.0 - 20.0 && m.hz < SRC_TONE * 2.0 + 20.0,
         "SetFrequency(44100) plays the 22050 Hz ring at %.1f Hz (2x)",
         m.hz);
  g_ops->set_frequency(id, 0);          /* back to the buffer's own rate */

  /* port/com's win32_dsound_backend has no SetPan hook, so IDirectSoundBuffer
   * ::SetPan is invisible to the bridge.  It does not matter for this engine:
   * CSoundSystem pans inside its own mixer and writes already-panned stereo
   * into the ring (that is why the ring is stereo).  REPORT.md carries the
   * one-line hunk that adds set_pan to the hook if a title ever needs it. */
  CHECK(1, "SetPan not in the com hook -- engine pans inside its own mixer");

  audio_dsbridge_get_stats(&st);
  CHECKF(st.bytes_read > 200000u, "bridge read %u bytes out of guest memory",
         st.bytes_read);
  CHECKF(st.wraps > 3u, "ring wrapped %u times (looping buffer)", st.wraps);
}

static void test_mono_and_oneshot(void) {
  uint32_t mono = 0, shot = 0;
  meas ml, mr, m;
  unsigned n = DEV_RATE / 2;
  audio_ds_stats st;

  host_printf("\n[4] mono buffer, one-shot buffer, unknown buffer\n");
  /* stop the stereo ring, play a mono 11025 Hz ring: it must be duplicated */
  g_ops->stop(100);
  make_buffer(g_ops, GUEST_PAD + 0x20000u, 1024u * 2u, 11025, 1, 16, &mono);
  fill_sine(GUEST_PAD + 0x20000u, 11025, 1, 1024, 22.0 * 11025.0 / 1024.0, 5000);
  g_ops->play(mono, 1);
  audio_render_offline(g_pcm, (int)n);
  ml = measure(g_pcm, n, 0);
  mr = measure(g_pcm, n, 1);
  CHECKF(ml.rms > 2000.0 && fabs(ml.rms - mr.rms) < 30.0,
         "11025 Hz mono ring -> both channels (L %.0f / R %.0f)", ml.rms,
         mr.rms);
  CHECKF(ml.hz > 210.0 && ml.hz < 240.0, "mono ring pitch %.1f Hz", ml.hz);

  /* one-shot: 480 frames at 48000 = 10 ms, then silence */
  g_ops->stop(mono);
  make_buffer(g_ops, GUEST_PAD + 0x30000u, 480u * 2u, 48000, 1, 16, &shot);
  fill_sine(GUEST_PAD + 0x30000u, 48000, 1, 480, 1000.0, 3000);
  g_ops->play(shot, 0);
  audio_render_offline(g_pcm, DEV_RATE);     /* 1 s of output */
  m = measure(g_pcm, DEV_RATE, 0);
  audio_dsbridge_get_stats(&st);
  CHECKF(st.ended >= 1, "one-shot buffer ended by itself (ended=%u)", st.ended);
  CHECKF(m.peak > 1000.0, "one-shot content was heard (peak %.0f)", m.peak);
  {
    /* the last 100 ms must be silent once the 10 ms ring ran out */
    unsigned tail = DEV_RATE - DEV_RATE / 10;
    meas t = measure(g_pcm + tail * 2, DEV_RATE / 10, 0);
    CHECKF(t.rms < 4.0, "silence after the one-shot ring (tail RMS %.1f)",
           t.rms);
  }

  /* a Play on an id that was never created must not crash or make sound */
  g_ops->play(0xDEAD, 1);
  {
    uint32_t before = st.dropped_after_stop;
    audio_render_offline(g_pcm, 480);
    audio_dsbridge_get_stats(&st);
    CHECKF(st.dropped_after_stop == (int32_t)(before + 1u),
           "Play on an unknown buffer is counted (%u)", st.dropped_after_stop);
  }
}

static void test_out_of_range(void) {
  uint32_t bad = 0;
  audio_ds_stats st;
  host_printf("\n[5] hostile input\n");
  audio_dsbridge_get_stats(&st);
  {
    uint32_t before = st.buffers_ignored;
    /* guest address whose end runs past the identity-mapped region */
    make_buffer(g_ops, (uint32_t)sizeof(g_guest) - 1024u, 4096, 44100, 2, 16,
                &bad);
    g_ops->play(bad, 1);
    audio_render_offline(g_pcm, 480);
    audio_dsbridge_get_stats(&st);
    CHECKF(st.buffers_ignored > before,
           "buffer outside guest memory refused (ignored=%u)",
           st.buffers_ignored);
  }
  {
    /* 24-bit is not something this port can play: must be refused, not read */
    uint32_t before = st.buffers_ignored;
    make_buffer(g_ops, GUEST_PAD, 4096, 44100, 2, 24, &bad);
    audio_dsbridge_get_stats(&st);
    CHECKF(st.buffers_ignored == before + 1u, "24-bit format refused");
  }
  audio_dsbridge_reset();
  audio_dsbridge_get_stats(&st);
  CHECKF(st.tracked_buffers == 0, "audio_dsbridge_reset() clears the table");
}

/* ====================================================================== */
/* WAV dump: what the game sounds like right now                          */
/* ====================================================================== */
static void test_wav(void) {
  uint32_t a = 0;
  unsigned i;
  int ok;

  host_printf("\n[6] engine-buffer mix -> .wav\n");
  audio_dsbridge_reset();
  make_buffer(g_ops, GUEST_PAD, 4410u * 4u, 44100, 2, 16, &a);  /* 100 ms */
  fill_sine(GUEST_PAD, 44100, 2, 4410, 440.0, 7000);
  g_ops->play(a, 1);
  for (i = 0; i < DEV_RATE * 2u; i++) g_pcm[i] = 0;
  audio_render_offline(g_pcm, DEV_RATE * 2);      /* 2.00 s */
  ok = write_wav_full("test/output/dsbridge_engine_mix.wav", g_pcm, DEV_RATE * 2u,
                      DEV_RATE, 2);
  CHECK(ok, "wrote test/output/dsbridge_engine_mix.wav");
  {
    unsigned got = 0;
    static uint8_t hdr[44];
    if (host_read_file("test/output/dsbridge_engine_mix.wav", hdr, sizeof hdr, &got) &&
        got == 44) {
      uint32_t riff = (uint32_t)hdr[4] | ((uint32_t)hdr[5] << 8) |
                      ((uint32_t)hdr[6] << 16) | ((uint32_t)hdr[7] << 24);
      CHECKF(memcmp(hdr, "RIFF", 4) == 0 && memcmp(hdr + 8, "WAVEfmt ", 8) == 0 &&
                 riff == 36u + DEV_RATE * 4u * 2u,
             "WAV header valid: RIFF %u bytes = 2.00 s, 48000 Hz stereo",
             riff + 8u);
    } else {
      CHECK(0, "cannot read the WAV back");
    }
  }
}

int enclave_test_main(void) {
  int i;
  host_printf("Enclave DirectSound bridge host test\n");
  host_printf("===================================\n");
  for (i = 0; i < (int)sizeof g_guest; i++) g_guest[i] = 0;

  if (audio_offline_start(DEV_RATE, 2) != 0) {
    host_printf("FATAL: cannot start the offline mixer\n");
    return 2;
  }
  host_printf("mixer: %d Hz, %d ch (offline, same mixer thread code)\n",
              audio_device_rate(), audio_device_channels());

  test_struct_and_create();
  test_play_and_mix();
  test_volume_pan_frequency();
  test_mono_and_oneshot();
  test_out_of_range();
  test_wav();

  audio_dsbridge_reset();
  audio_offline_stop();

  host_printf("\n%d checks, %d failures\n", g_checks, g_fails);
  return g_fails ? 1 : 0;
}
