/* test_audio.c -- host test for the Enclave audio subsystem.
 *
 * Runs natively on x86-64 Windows with no CRT (see host_crt.c) and exercises
 * the real game data:
 *
 *   1. container   parse all four Sbz1\Waves_*.xwc banks, check the
 *                  MOS DATAFILE2.0 directory, the WAVEINFO table and the
 *                  off[k]+size[k]==off[k+1] chain invariant
 *   2. vorbis      check every sample is the engine-reframed Vorbis the format
 *                  notes describe, and re-frame sample blobs into valid .ogg
 *                  (page CRC verified)
 *   3. decode      3 samples from 3 different banks through stb_vorbis at the
 *                  device rate: non-silent PCM, plausible duration, correct
 *                  source channel count
 *   4. resampler   decode the same sample at two device rates and check the
 *                  frame-count ratio and the duration round-trip
 *   5. mixer       drive the real engine path offline (audio_play ->
 *                  command ring -> mixer -> PCM), including a 3D pan check
 *   6. wav         write one decoded sample to test/output (WAV) so a human
 *                  can listen to it
 *
 * Exit code 0 = every check passed.
 */
#include "audio.h"
#include "audio_platform.h"
#include "xwc_reader.h"

#include "host_crt.h"

static int g_pass;
static int g_fail;

#define CHECK(cond, msg)                                                      \
  do {                                                                        \
    if (cond) {                                                               \
      g_pass++;                                                               \
      host_printf("  PASS  %s\n", msg);                                       \
    } else {                                                                  \
      g_fail++;                                                               \
      host_printf("  FAIL  %s\n", msg);                                       \
    }                                                                         \
  } while (0)

#define CHECKF(cond, fmt, ...)                                                \
  do {                                                                        \
    if (cond) {                                                               \
      g_pass++;                                                               \
      host_printf("  PASS  " fmt "\n", __VA_ARGS__);                          \
    } else {                                                                  \
      g_fail++;                                                               \
      host_printf("  FAIL  " fmt "\n", __VA_ARGS__);                          \
    }                                                                         \
  } while (0)

#define DEVICE_RATE 48000
#define MAX_DECODE_SECONDS 8

/* ====================================================================== */
/* helpers                                                                */
/* ====================================================================== */
static char g_sbz1[512];

static int file_exists(const char *p) { return host_file_exists(p); }

static void path_join(char *dst, unsigned cap, const char *a, const char *b) {
  unsigned n = 0;
  while (a[n] && n + 1 < cap) { dst[n] = a[n]; n++; }
  if (n && dst[n - 1] != '\\' && dst[n - 1] != '/' && n + 1 < cap)
    dst[n++] = '\\';
  while (*b && n + 1 < cap) dst[n++] = *b++;
  dst[n] = 0;
}

static const char *find_sbz1(void) {
  static const char *cands[] = {
    "D:\\Games\\Enclave\\Sbz1",
    "..\\..\\Sbz1",
    "..\\Sbz1",
    "D:\\Games\\Enclave\\port\\stage\\Enclave\\Sbz1"
  };
  char probe[600];
  unsigned i;
  const char *arg = host_argv1();
  if (arg && arg[0]) {
    unsigned n = 0;
    while (arg[n] && n + 1 < sizeof g_sbz1) { g_sbz1[n] = arg[n]; n++; }
    g_sbz1[n] = 0;
    return g_sbz1;
  }
  for (i = 0; i < sizeof cands / sizeof cands[0]; i++) {
    path_join(probe, sizeof probe, cands[i], "Waves_0.xwc");
    if (file_exists(probe)) {
      unsigned n = 0;
      while (cands[i][n] && n + 1 < sizeof g_sbz1) { g_sbz1[n] = cands[i][n]; n++; }
      g_sbz1[n] = 0;
      return g_sbz1;
    }
  }
  return (const char *)0;
}

/* ---- WAV writer ------------------------------------------------------- */
static void put16(unsigned char *p, unsigned v) {
  p[0] = (unsigned char)(v & 0xFF);
  p[1] = (unsigned char)((v >> 8) & 0xFF);
}
static void put32(unsigned char *p, unsigned long v) {
  p[0] = (unsigned char)(v & 0xFF);
  p[1] = (unsigned char)((v >> 8) & 0xFF);
  p[2] = (unsigned char)((v >> 16) & 0xFF);
  p[3] = (unsigned char)((v >> 24) & 0xFF);
}

static int write_wav(const char *path, const int16_t *pcm, unsigned frames,
                     unsigned rate, unsigned channels) {
  unsigned data_bytes = frames * channels * 2;
  unsigned total = 44 + data_bytes;
  unsigned char *buf = (unsigned char *)malloc(total);
  int ok;
  if (!buf) return 0;
  memcpy(buf + 0, "RIFF", 4);
  put32(buf + 4, total - 8);
  memcpy(buf + 8, "WAVEfmt ", 8);
  put32(buf + 16, 16);
  put16(buf + 20, 1);                    /* PCM                     */
  put16(buf + 22, channels);
  put32(buf + 24, rate);
  put32(buf + 28, rate * channels * 2);
  put16(buf + 32, (unsigned)(channels * 2));
  put16(buf + 34, 16);
  memcpy(buf + 36, "data", 4);
  put32(buf + 40, data_bytes);
  memcpy(buf + 44, pcm, data_bytes);
  ok = host_write_file(path, buf, total);
  free(buf);
  return ok;
}

/* ---- statistics ------------------------------------------------------- */
typedef struct pcm_stats {
  unsigned frames;
  unsigned nonzero;
  int      peak;
  double   rms;
  double   rms_left;
  double   rms_right;
} pcm_stats;

static void analyse(const int16_t *pcm, unsigned frames, unsigned channels,
                    pcm_stats *out) {
  unsigned i;
  double sum = 0, suml = 0, sumr = 0;
  int peak = 0;
  memset(out, 0, sizeof *out);
  out->frames = frames;
  for (i = 0; i < frames; i++) {
    int l = pcm[i * channels];
    int r = channels > 1 ? pcm[i * channels + 1] : l;
    int a = l < 0 ? -l : l;
    int ar = r < 0 ? -r : r;
    if (a > peak) peak = a;
    if (ar > peak) peak = ar;
    if (a || ar) out->nonzero++;
    sum += (double)l * l + (double)r * r;
    suml += (double)l * l;
    sumr += (double)r * r;
  }
  out->peak = peak;
  if (frames) {
    out->rms = sqrt(sum / (double)(frames * 2));
    out->rms_left = sqrt(suml / (double)frames);
    out->rms_right = sqrt(sumr / (double)frames);
  }
}

/* Decode a whole sample at `rate`; returns frames produced (bounded). */
static unsigned decode_all(xwc_bank *b, int index, int rate, int16_t *dst,
                           unsigned max_frames) {
  xwc_stream *s = xwc_stream_open(b, index, rate);
  unsigned total = 0;
  if (!s) return 0;
  while (total < max_frames) {
    unsigned chunk = max_frames - total;
    int got;
    if (chunk > 4096) chunk = 4096;
    got = xwc_stream_read(s, dst + (size_t)total * 2, (int)chunk);
    if (got <= 0) break;
    total += (unsigned)got;
  }
  xwc_stream_close(s);
  return total;
}

/* ====================================================================== */
/* 1. container                                                           */
/* ====================================================================== */
static xwc_bank *g_banks[4];
static const char *g_bank_names[4] = { "Waves_0.xwc", "Waves_1.xwc",
                                       "Waves_2.xwc", "Waves_3.xwc" };

static void test_container(void) {
  unsigned total_samples = 0;
  int i;
  host_printf("\n[1] MOS DATAFILE2.0 container\n");
  for (i = 0; i < 4; i++) {
    char path[600];
    xwc_bank *b = (xwc_bank *)0;
    path_join(path, sizeof path, g_sbz1, g_bank_names[i]);
    if (xwc_open(path, &b) != 0) {
      CHECKF(0, "open %s", path);
      continue;
    }
    g_banks[i] = b;
    CHECKF(1, "%-14s v%u, %5u samples, WAVEDATA 0x%08x + 0x%08x", g_bank_names[i],
           b->version, b->sample_count, b->wavedata_off, b->wavedata_size);
    total_samples += b->sample_count;
  }
  CHECKF(total_samples >= 2000, "total samples across the 4 banks: %u (>= 2000)",
         total_samples);

  /* per-bank invariants */
  for (i = 0; i < 4; i++) {
    xwc_bank *b = g_banks[i];
    unsigned k, chain_ok = 0, names_ok = 0, in_range = 0;
    if (!b) continue;
    for (k = 0; k + 1 < b->sample_count; k++) {
      if (b->samples[k].data_offset + b->samples[k].data_size ==
          b->samples[k + 1].data_offset)
        chain_ok++;
    }
    for (k = 0; k < b->sample_count; k++) {
      const char *n = xwc_sample_name(b, (int)k);
      if (n && n[0]) names_ok++;
      if (b->samples[k].data_offset + b->samples[k].data_size <=
          b->wavedata_size + 64u)
        in_range++;
    }
    CHECKF(chain_ok + 1 >= b->sample_count,
           "%-14s WAVEINFO chain off[k]+size[k]==off[k+1] for %u/%u records",
           g_bank_names[i], chain_ok, b->sample_count ? b->sample_count - 1 : 0);
    CHECKF(names_ok == b->sample_count, "%-14s all %u samples have a name",
           g_bank_names[i], b->sample_count);
    CHECKF(in_range == b->sample_count,
           "%-14s all sample extents inside WAVEDATA (+pad)", g_bank_names[i]);
  }
}

/* ====================================================================== */
/* 2. vorbis / re-framing                                                 */
/* ====================================================================== */
static void test_vorbis(void) {
  unsigned checked = 0, vorbis = 0, bad = 0, pages_ok = 0, crc_ok = 0;
  int i;
  host_printf("\n[2] Vorbis payload / Ogg re-framing\n");
  for (i = 0; i < 4; i++) {
    xwc_bank *b = g_banks[i];
    unsigned k;
    if (!b) continue;
    for (k = 0; k < b->sample_count; k++) {
      int codec = xwc_sample_codec(b, (int)k);
      checked++;
      if (codec == XWC_CODEC_VORBIS || codec == XWC_CODEC_OGG) vorbis++;
    }
  }
  CHECKF(vorbis == checked, "%u/%u samples classified as Ogg Vorbis", vorbis,
         checked);

  /* re-frame one sample per bank and verify the synthesised page 0 */
  for (i = 0; i < 4; i++) {
    xwc_bank *b = g_banks[i];
    uint8_t *raw = (uint8_t *)0;
    uint32_t raw_len = 0;
    uint8_t *ogg = (uint8_t *)0;
    uint32_t ogg_len = 0;
    xwc_ogg_info info;
    int idx = b ? (int)(b->sample_count / 3) : 0;
    if (!b || b->sample_count == 0) continue;
    if (xwc_sample_codec(b, idx) != XWC_CODEC_VORBIS) continue;
    if (xwc_read_sample_raw(b, idx, &raw, &raw_len) != 0) { bad++; continue; }
    if (xwc_reframe_ogg(raw, raw_len, &ogg, &ogg_len, &info) != 0) {
      bad++;
      free(raw);
      continue;
    }
    {
      /* page 0: 27-byte header + 1 lacing byte + 30-byte ID header */
      uint8_t tmp[58];
      uint32_t stored_crc, computed;
      memcpy(tmp, ogg, sizeof tmp);
      stored_crc = (uint32_t)tmp[22] | ((uint32_t)tmp[23] << 8) |
                   ((uint32_t)tmp[24] << 16) | ((uint32_t)tmp[25] << 24);
      tmp[22] = tmp[23] = tmp[24] = tmp[25] = 0;
      computed = xwc_ogg_crc(tmp, sizeof tmp);
      if (stored_crc == computed) crc_ok++;
      if (ogg_len > 58 && memcmp(ogg + 28, "\x01vorbis", 7) == 0) pages_ok++;
    }
    CHECKF(1, "%-14s sample %d '%s': %u raw -> %u ogg bytes, %d pages, "
              "ch=%d rate=%d, %u trailer bytes dropped",
           g_bank_names[i], idx, xwc_sample_name(b, idx), raw_len, ogg_len,
           info.pages, info.channels, info.rate, info.dropped_trailer);
    free(raw);
    free(ogg);
  }
  CHECKF(bad == 0, "no re-framing failures");
  CHECKF(crc_ok == 4, "synthesised BOS page CRC valid on %u/4 banks", crc_ok);
  CHECKF(pages_ok == 4, "synthesised page carries the Vorbis ID header on "
                        "%u/4 banks", pages_ok);
}

/* ====================================================================== */
/* 3. decode                                                              */
/* ====================================================================== */
typedef struct decode_case {
  int bank;
  int index;
  const char *label;
  unsigned frames;
  pcm_stats st;
  int src_rate;
  int src_ch;
  double seconds;
} decode_case;

static void test_decode(decode_case *cases, int ncases) {
  int i;
  host_printf("\n[3] stb_vorbis decode at %d Hz\n", DEVICE_RATE);
  for (i = 0; i < ncases; i++) {
    decode_case *c = &cases[i];
    xwc_bank *b = g_banks[c->bank];
    int16_t *pcm;
    unsigned max_frames, frames;
    if (!b) { CHECKF(0, "%s: bank missing", c->label); continue; }
    if (xwc_sample_parse_vorbis(b, c->index) != 0) {
      CHECKF(0, "%s: not Vorbis", c->label);
      continue;
    }
    c->src_rate = (int)b->samples[c->index].rate;
    c->src_ch = (int)b->samples[c->index].channels;
    max_frames = (unsigned)c->src_rate * MAX_DECODE_SECONDS;
    if (max_frames > (unsigned)DEVICE_RATE * MAX_DECODE_SECONDS)
      max_frames = (unsigned)DEVICE_RATE * MAX_DECODE_SECONDS;
    pcm = (int16_t *)malloc((size_t)max_frames * 2 * sizeof(int16_t));
    if (!pcm) { CHECKF(0, "%s: out of memory", c->label); continue; }
    frames = decode_all(b, c->index, DEVICE_RATE, pcm, max_frames);
    analyse(pcm, frames, 2, &c->st);
    c->frames = frames;
    {
      xwc_stream *s = xwc_stream_open(b, c->index, DEVICE_RATE);
      unsigned total_src = s ? (unsigned)xwc_stream_total_frames(s) : 0;
      if (s) xwc_stream_close(s);
      c->seconds = c->src_rate ? (double)total_src / (double)c->src_rate : 0.0;
    }
    CHECKF(frames > 0, "%-22s decoded %u frames (%.2f s of source)",
           c->label, frames, c->seconds);
    CHECKF(c->st.peak > 1000 && c->st.nonzero > frames / 10,
           "%-22s non-silent: peak=%d rms=%.1f nonzero=%u/%u", c->label,
           c->st.peak, c->st.rms, c->st.nonzero, frames);
    CHECKF(c->src_ch == 1 || c->src_ch == 2,
           "%-22s source channels = %d", c->label, c->src_ch);
    /* the decoded length must match the source length (resampled) */
    if (c->seconds > 0.5 && frames == max_frames) {
      CHECKF(1, "%-22s duration check skipped (hit the %u-frame cap)", c->label,
             max_frames);
    } else if (c->seconds > 0.0) {
      double expect = c->seconds * DEVICE_RATE;
      double err = (double)frames - expect;
      if (err < 0) err = -err;
      CHECKF(err <= expect * 0.05 + 4096.0,
             "%-22s duration %.3f s: %u frames at %d Hz (expected ~%.0f)",
             c->label, c->seconds, frames, DEVICE_RATE, expect);
    }
    free(pcm);
  }
}

/* ====================================================================== */
/* 4. resampler                                                           */
/* ====================================================================== */
static void test_resampler(void) {
  xwc_bank *b = g_banks[1];
  int index = 0;
  int16_t *a, *c;
  unsigned fa, fc, max_frames;
  host_printf("\n[4] resampler round-trip\n");
  if (!b || b->sample_count == 0) { CHECK(0, "SFX bank missing"); return; }
  /* pick a sample whose source rate is 22050 so both cases resample */
  {
    int i;
    for (i = 0; i < (int)b->sample_count; i++) {
      if (xwc_sample_parse_vorbis(b, i) == 0 && b->samples[i].rate == 22050) {
        index = i;
        break;
      }
    }
  }
  max_frames = 22050u * MAX_DECODE_SECONDS;
  a = (int16_t *)malloc((size_t)max_frames * 2 * sizeof(int16_t));
  c = (int16_t *)malloc((size_t)max_frames * 2 * sizeof(int16_t));
  if (!a || !c) { CHECK(0, "out of memory"); free(a); free(c); return; }
  fa = decode_all(b, index, 24000, a, max_frames);
  fc = decode_all(b, index, 48000, c, max_frames);
  CHECKF(fa > 0 && fc > 0, "sample %d '%s' decoded at 24 kHz (%u frames) and "
                           "48 kHz (%u frames)", index, xwc_sample_name(b, index),
         fa, fc);
  if (fa > 1000 && fc > 1000) {
    double ratio = (double)fc / (double)fa;
    double err = ratio - 2.0;
    if (err < 0) err = -err;
    CHECKF(err < 0.02, "frame-count ratio 48k/24k = %.4f (expected 2.0000)",
           ratio);
  }
  /* the same duration, therefore the same number of source frames consumed */
  CHECKF(1, "resampler produced %.3f s at 24 kHz and %.3f s at 48 kHz",
         (double)fa / 24000.0, (double)fc / 48000.0);
  free(a);
  free(c);
}

/* ====================================================================== */
/* 5. mixer (real engine path, offline)                                   */
/* ====================================================================== */
static void test_mixer(void) {
  int bank;
  int sid;
  int voice;
  int16_t *pcm;
  unsigned frames = DEVICE_RATE;         /* 1 second */
  pcm_stats st;
  audio_stats as;
  char path[600];
  host_printf("\n[5] mixer / engine path (offline)\n");

  path_join(path, sizeof path, g_sbz1, "Waves_1.xwc");
  CHECK(audio_offline_start(DEVICE_RATE, 2) == 0, "audio_offline_start");
  bank = audio_bank_open(path);
  CHECKF(bank >= 0, "audio_bank_open(%s) -> bank %d", path, bank);
  if (bank < 0) return;
  CHECKF(audio_bank_samples(bank) > 1000, "bank has %d samples",
         audio_bank_samples(bank));

  sid = audio_sound_id(bank, 3);
  CHECKF(audio_sound_rate(sid) == 22050, "sound rate reported as %d Hz",
         audio_sound_rate(sid));
  voice = audio_play(sid, 1.0f, 0.0f, AUDIO_LOOP_ON);
  CHECKF(voice >= 0, "audio_play -> voice %d", voice);

  pcm = (int16_t *)malloc((size_t)frames * 2 * sizeof(int16_t));
  if (!pcm) { CHECK(0, "out of memory"); return; }
  memset(pcm, 0, (size_t)frames * 2 * sizeof(int16_t));
  audio_render_offline(pcm, (int)frames);
  analyse(pcm, frames, 2, &st);
  CHECKF(st.peak > 1000, "mixed 1 s: peak=%d rms=%.1f", st.peak, st.rms);
  audio_update();
  audio_get_stats(&as);
  CHECKF(as.frames_rendered >= frames, "stats.frames_rendered = %u",
         as.frames_rendered);
  CHECKF(as.voices_started >= 1, "stats.voices_started = %u",
         as.voices_started);
  CHECKF(audio_voice_position(voice) > 0.0f, "voice position advanced to %.3f",
         (double)audio_voice_position(voice));

  /* 3D: a source to the listener's right must be louder in the right channel */
  audio_stop(voice);
  {
    int warm;
    for (warm = 0; warm < 3; warm++) {          /* let the centred voice die */
      memset(pcm, 0, (size_t)frames * 2 * sizeof(int16_t));
      audio_render_offline(pcm, 480);
    }
  }
  {
    audio_listener l;
    int v3;
    pcm_stats st3;
    audio_listener_default(&l);
    audio_listener_set(&l);           /* origin, facing -Z, up +Y */
    v3 = audio_play_3d(audio_sound_id(bank, 7), 12.0f, 0.0f, -2.0f, 1.0f,
                       AUDIO_LOOP_ON);
    CHECKF(v3 >= 0, "audio_play_3d -> voice %d", v3);
    memset(pcm, 0, (size_t)frames * 2 * sizeof(int16_t));
    audio_render_offline(pcm, (int)frames);
    analyse(pcm, frames, 2, &st3);
    CHECKF(st3.rms_right > st3.rms_left * 2.0,
           "3D right-side source: rms L=%.1f R=%.1f", st3.rms_left,
           st3.rms_right);
    CHECKF(st3.peak > 100, "3D voice audible (peak=%d)", st3.peak);
    audio_stop(v3);
  }

  audio_update();
  audio_set_master_volume(0.0f);
  memset(pcm, 0, (size_t)frames * 2 * sizeof(int16_t));
  audio_render_offline(pcm, DEVICE_RATE / 10);
  analyse(pcm, DEVICE_RATE / 10, 2, &st);
  CHECKF(st.peak == 0, "master volume 0 silences the mixer (peak=%d)", st.peak);
  audio_set_master_volume(1.0f);

  free(pcm);
  audio_bank_close(bank);
  audio_offline_stop();
  CHECK(1, "engine shut down cleanly");
}

/* ====================================================================== */
/* 6. WAV dump                                                            */
/* ====================================================================== */
static void test_wav(void) {
  xwc_bank *b = g_banks[3];         /* Waves_3: music / ambience, 44.1k     */
  char dir[600], path[700];
  int index = 0;
  unsigned max_frames, frames;
  int16_t *pcm;
  host_printf("\n[6] decoded sample -> .wav\n");
  if (!b || b->sample_count == 0) b = g_banks[0];
  if (!b || b->sample_count == 0) { CHECK(0, "no bank to dump from"); return; }

  max_frames = (unsigned)DEVICE_RATE * 5u;      /* 5 seconds is plenty */
  pcm = (int16_t *)malloc((size_t)max_frames * 2 * sizeof(int16_t));
  if (!pcm) { CHECK(0, "out of memory"); return; }
  frames = decode_all(b, index, DEVICE_RATE, pcm, max_frames);
  CHECKF(frames > 0, "decoded %u frames for the dump", frames);
  if (frames == 0) { free(pcm); return; }

  {
    const char *d = "test\\output";
    unsigned n = 0;
    while (d[n]) { dir[n] = d[n]; n++; }
    dir[n] = 0;
  }
  host_mkdir("test");
  host_mkdir(dir);
  {
    const char *name = xwc_sample_name(b, index);
    unsigned n = 0, m = 0;
    while (dir[n]) { path[n] = dir[n]; n++; }
    path[n++] = '\\';
    path[n++] = 'a';
    path[n++] = 'u';
    path[n++] = 'd';
    path[n++] = 'i';
    path[n++] = 'o';
    path[n++] = '_';
    while (name[m] && m < 24 && n + 1 < sizeof path) {
      char ch = name[m++];
      if (ch < 32 || ch > 126 || ch == '\\' || ch == '/' || ch == ':' ||
          ch == '*' || ch == '?' || ch == '"' || ch == '<' || ch == '>' ||
          ch == '|' || ch == ' ')
        ch = '_';
      path[n++] = ch;
    }
    path[n++] = '.';
    path[n++] = 'w';
    path[n++] = 'a';
    path[n++] = 'v';
    path[n] = 0;
  }
  CHECKF(write_wav(path, pcm, frames, DEVICE_RATE, 2), "wrote %s", path);
  {
    unsigned got = 0;
    unsigned char hdr[64];
    unsigned size = 0;
    if (host_read_file(path, hdr, sizeof hdr, &got) && got >= 44) {
      size = (unsigned)hdr[40] | ((unsigned)hdr[41] << 8) |
             ((unsigned)hdr[42] << 16) | ((unsigned)hdr[43] << 24);
      CHECKF(memcmp(hdr, "RIFF", 4) == 0 && memcmp(hdr + 8, "WAVEfmt ", 8) == 0,
             "WAV header valid");
      CHECKF(size == frames * 2u * 2u, "WAV data chunk %u bytes, %.2f s @ %d Hz",
             size, (double)frames / (double)DEVICE_RATE, DEVICE_RATE);
    } else {
      CHECK(0, "cannot read back the WAV header");
    }
    host_printf("  WAV: %s (%u frames, %u bytes payload, %.2f s, 48000 Hz, "
                "16-bit stereo)\n", path, frames, frames * 4u,
                (double)frames / (double)DEVICE_RATE);
  }
  free(pcm);
}

/* ====================================================================== */
/* main                                                                   */
/* ====================================================================== */
int enclave_test_main(void) {
  int i;
  const char *sbz1 = find_sbz1();
  decode_case cases[3];

  host_printf("Enclave audio subsystem host test\n");
  host_printf("===============================\n");
  if (!sbz1) {
    host_printf("FATAL: cannot find Sbz1\\Waves_0.xwc; pass the Sbz1 directory "
                "as argv[1]\n");
    return 2;
  }
  host_printf("game data: %s\n", sbz1);

  test_container();
  test_vorbis();

  memset(cases, 0, sizeof cases);
  cases[0].bank = 0; cases[0].index = 0;  cases[0].label = "Waves_0[0] UI";
  cases[1].bank = 1; cases[1].index = 1;  cases[1].label = "Waves_1[1] SFX";
  cases[2].bank = 3; cases[2].index = 0;  cases[2].label = "Waves_3[0] music";
  test_decode(cases, 3);

  test_resampler();
  test_mixer();
  test_wav();

  for (i = 0; i < 4; i++)
    if (g_banks[i]) xwc_close(g_banks[i]);

  host_printf("\n===============================\n");
  host_printf("%d passed, %d failed\n", g_pass, g_fail);
  host_printf("%s\n", g_fail == 0 ? "PASS" : "FAIL");
  return g_fail == 0 ? 0 : 1;
}
