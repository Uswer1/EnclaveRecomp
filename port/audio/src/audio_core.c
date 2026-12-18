/* audio_core.c -- voice management and the mixer.
 *
 * Threading model
 * ---------------
 *   guest thread      audio_play()/audio_stop()/audio_update()/bank open.
 *                     Never blocks, never decodes, never allocates on the
 *                     playback path: audio_play() claims a voice slot with a
 *                     CAS and pushes one 48-byte command into a lock-free ring.
 *   mixer thread      Drains the command ring (this is where a sample is read
 *                     from the .xwc bank, re-framed and handed to stb_vorbis),
 *                     then renders one 10 ms period at a time into the device
 *                     backend ring.  Owns every decoded stream.
 *   device thread     AAudio's callback (or, on the host, a paced stub thread)
 *                     drains the backend ring.  Touches nothing else.
 *
 * Every shared scalar that crosses a thread boundary uses the __atomic helpers
 * from audio_platform.h; the rings are single-producer/single-consumer so no
 * lock is needed on the audio path.  The only mutex protects the bank table,
 * which changes at level load, not per period.
 */
#include "audio_internal.h"
#include "audio_dsbridge.h"     /* engine DirectSound buffers -> this mixer */

/* ====================================================================== */
/* Small helpers                                                          */
/* ====================================================================== */
static float clampf(float v, float lo, float hi) {
  if (v < lo) return lo;
  if (v > hi) return hi;
  return v;
}

static int16_t clip16(int32_t v) {
  if (v > 32767) return 32767;
  if (v < -32768) return -32768;
  return (int16_t)v;
}

/* ====================================================================== */
/* Frame ring                                                             */
/* ====================================================================== */
int audio_ring_init(audio_ring *r, uint32_t frames, uint32_t channels) {
  uint32_t cap = 1;
  memset(r, 0, sizeof *r);
  if (frames < 64) frames = 64;
  while (cap < frames) cap <<= 1;
  r->data = (int16_t *)calloc((size_t)cap * channels, sizeof(int16_t));
  if (!r->data) return -1;
  r->cap = cap;
  r->mask = cap - 1;
  r->channels = channels;
  return 0;
}

void audio_ring_free(audio_ring *r) {
  free(r->data);
  memset(r, 0, sizeof *r);
}

uint32_t audio_ring_space(const audio_ring *r) {
  uint32_t w = A_LOAD_ACQ(&r->w);
  uint32_t rd = A_LOAD_ACQ(&r->r);
  return r->cap - (w - rd);
}

uint32_t audio_ring_avail(const audio_ring *r) {
  uint32_t w = A_LOAD_ACQ(&r->w);
  uint32_t rd = A_LOAD_ACQ(&r->r);
  return w - rd;
}

uint32_t audio_ring_write(audio_ring *r, const int16_t *src, uint32_t frames) {
  uint32_t w = r->w;                    /* producer owns w */
  uint32_t rd = A_LOAD_ACQ(&r->r);
  uint32_t free_frames = r->cap - (w - rd);
  uint32_t ch = r->channels;
  uint32_t first;
  if (frames > free_frames) frames = free_frames;
  if (frames == 0) return 0;
  first = r->cap - (w & r->mask);
  if (first > frames) first = frames;
  memcpy(r->data + (size_t)(w & r->mask) * ch, src, (size_t)first * ch * 2);
  if (frames > first)
    memcpy(r->data, src + (size_t)first * ch,
           (size_t)(frames - first) * ch * 2);
  A_STORE_REL(&r->w, w + frames);
  return frames;
}

uint32_t audio_ring_read(audio_ring *r, int16_t *dst, uint32_t frames) {
  uint32_t rd = r->r;                   /* consumer owns r */
  uint32_t w = A_LOAD_ACQ(&r->w);
  uint32_t avail = w - rd;
  uint32_t ch = r->channels;
  uint32_t first;
  if (frames > avail) frames = avail;
  if (frames == 0) return 0;
  first = r->cap - (rd & r->mask);
  if (first > frames) first = frames;
  memcpy(dst, r->data + (size_t)(rd & r->mask) * ch, (size_t)first * ch * 2);
  if (frames > first)
    memcpy(dst + (size_t)first * ch, r->data,
           (size_t)(frames - first) * ch * 2);
  A_STORE_REL(&r->r, rd + frames);
  return frames;
}

/* ====================================================================== */
/* State                                                                  */
/* ====================================================================== */
enum { VOICE_FREE = 0, VOICE_PENDING = 1, VOICE_ACTIVE = 2, VOICE_DONE = 3 };

#define CMD_RING 256
#define GP_BUF_FRAMES 4096
#define GP_DESC 64
#define GP_SCRATCH_FRAMES 1024

typedef struct audio_cmd {
  uint32_t slot;
  uint32_t gen;
  int32_t  sound_id;
  float    volume;
  float    pan;
  float    x, y, z;
  int32_t  loop;
  int32_t  use3d;
} audio_cmd;

typedef struct audio_voice {
  uint32_t    state;        /* atomic: VOICE_*                            */
  uint32_t    gen;
  uint32_t    stop;         /* atomic: stop requested                     */
  int32_t     bank_slot;
  int32_t     sample;
  int32_t     sound_id;
  int32_t     loop;
  int32_t     use3d;
  float       volume;
  float       pan;
  float       x, y, z;
  int32_t     gain_l, gain_r;   /* q15, master volume applied             */
  xwc_stream *stream;
  uint32_t    frames_out;
  uint32_t    total_out;
} audio_voice;

static struct audio_state {
  int          ready;         /* rate/channels valid                      */
  int          offline;       /* no device: caller drives the mixer        */
  int          running;       /* atomic: mixer thread should run           */
  int          paused;        /* atomic                                    */
  int          rate;
  int          channels;
  int          period;        /* frames per mixer period                   */
  audio_thread thread;
  float        master;
  audio_listener listener;
  audio_mutex  bank_lock;
  /* Protects the guest-PCM ring/state, which the guest thread writes
   * (audio_guest_pcm_open/queue/flush/pause) while the mixer thread reads it
   * (gp_render).  The Bink movie audio feed flushes on every movie stop, so a
   * synchronous guest-thread flush must not race the mixer thread's read. */
  audio_mutex  gpcm_lock;
  int          gpcm_lock_ok;
  uint32_t     bank_closing[AUDIO_MAX_BANKS];
  xwc_bank    *banks[AUDIO_MAX_BANKS];
  audio_voice  voices[AUDIO_MAX_VOICES];
  audio_cmd    cmds[CMD_RING];
  uint32_t     cmd_w;
  uint32_t     cmd_r;
  audio_guest_pcm gpcm;
  audio_ring   gpcm_ring;
  int16_t      gp_scratch[GP_SCRATCH_FRAMES * 2];
  audio_stats  stats;
  /* mixer scratch (owned by the mixing thread) */
  int16_t     *voice_pcm;
  int16_t     *out_pcm;
  int32_t     *mix_l;
  int32_t     *mix_r;
  /* guest-PCM resampler state */
  int16_t     *gp_buf;
  int          gp_len;
  int          gp_cap;
  uint32_t     gp_pos_q16;
  uint32_t     gp_step_q16;
  int32_t      gp_last_l, gp_last_r;
  int          in_render;     /* atomic re-entrancy guard                 */
} A;

/* ====================================================================== */
/* Device / lifecycle                                                     */
/* ====================================================================== */
static int core_alloc(int rate, int channels) {
  int period;
  if (A.ready) return 0;
  if (rate <= 0) rate = 48000;
  if (channels <= 0) channels = 2;
  if (channels > 2) channels = 2;          /* the mixer is stereo internally */
  if (rate < 8000) rate = 8000;
  if (rate > 192000) rate = 192000;
  A.rate = rate;
  A.channels = channels;
  period = rate * AUDIO_PERIOD_MS / 1000;
  if (period < 64) period = 64;
  A.period = period;
  A.master = 1.0f;
  audio_listener_default(&A.listener);
  audio_mutex_init(&A.bank_lock);
  audio_mutex_init(&A.gpcm_lock);
  A.gpcm_lock_ok = 1;

  A.voice_pcm = (int16_t *)calloc((size_t)period * 2, sizeof(int16_t));
  A.out_pcm = (int16_t *)calloc((size_t)period * 2, sizeof(int16_t));
  A.mix_l = (int32_t *)calloc((size_t)period, sizeof(int32_t));
  A.mix_r = (int32_t *)calloc((size_t)period, sizeof(int32_t));
  A.gp_cap = GP_BUF_FRAMES;
  A.gp_buf = (int16_t *)calloc((size_t)A.gp_cap * 2, sizeof(int16_t));
  if (!A.voice_pcm || !A.out_pcm || !A.mix_l || !A.mix_r || !A.gp_buf)
    return -1;
  A.ready = 1;
  return 0;
}

static void core_free(void) {
  int i;
  audio_mutex_lock(&A.bank_lock);
  for (i = 0; i < AUDIO_MAX_VOICES; i++) {
    if (A.voices[i].stream) {
      xwc_stream_close(A.voices[i].stream);
      A.voices[i].stream = NULL;
    }
    A.voices[i].state = VOICE_FREE;
  }
  for (i = 0; i < AUDIO_MAX_BANKS; i++) {
    if (A.banks[i]) {
      xwc_close(A.banks[i]);
      A.banks[i] = NULL;
    }
  }
  audio_mutex_unlock(&A.bank_lock);
  audio_mutex_destroy(&A.bank_lock);
  if (A.gpcm_lock_ok) {
    audio_mutex_destroy(&A.gpcm_lock);
    A.gpcm_lock_ok = 0;
  }
  audio_ring_free(&A.gpcm_ring);
  free(A.voice_pcm); A.voice_pcm = NULL;
  free(A.out_pcm);   A.out_pcm = NULL;
  free(A.mix_l);     A.mix_l = NULL;
  free(A.mix_r);     A.mix_r = NULL;
  free(A.gp_buf);    A.gp_buf = NULL;
  memset(&A.gpcm, 0, sizeof A.gpcm);
  memset(&A.stats, 0, sizeof A.stats);
  A.gp_len = 0;
  A.ready = 0;
  A.offline = 0;
}

static void mixer_thread(void *arg);

int audio_offline_start(int rate, int channels) {
  if (A.ready) return 0;
  if (core_alloc(rate, channels) != 0) {
    audio_logf(AUDIO_LOG_ERROR, "audio: out of memory for the mixer\n");
    return -1;
  }
  A.offline = 1;
  A_STORE_RLX(&A.running, 0);
  audio_logf(AUDIO_LOG_INFO,
             "audio: offline mixer %d Hz, %d ch, %d-frame periods\n", A.rate,
             A.channels, A.period);
  return 0;
}

void audio_offline_stop(void) {
  A_STORE_RLX(&A.running, 0);
  if (!A.ready) return;
  core_free();
}

int audio_init(int rate, int channels) {
  int backend_rc;
  if (A.ready && !A.offline) return 0;
  if (core_alloc(rate, channels) != 0) {
    audio_logf(AUDIO_LOG_ERROR, "audio: out of memory for the mixer\n");
    return -1;
  }
  A.offline = 0;
  /* hook the engine's DirectSound buffers before the device starts pulling:
   * idempotent, and cheap enough to call from every entry point */
  audio_dsbridge_install();
  backend_rc = audio_backend_open(A.rate, A.channels);
  if (backend_rc != 0)
    audio_logf(AUDIO_LOG_ERROR,
               "audio: no output device; the mixer runs silently\n");
  /* a backend may have negotiated a different rate */
  if (audio_backend_rate() > 0) A.rate = audio_backend_rate();
  if (audio_backend_channels() > 0) A.channels = audio_backend_channels();
  A.period = A.rate * AUDIO_PERIOD_MS / 1000;
  if (A.period < 64) A.period = 64;
  audio_logf(AUDIO_LOG_INFO, "audio: %d Hz, %d ch, %d-frame periods (%d ms)\n",
             A.rate, A.channels, A.period, AUDIO_PERIOD_MS);
  A_STORE_RLX(&A.paused, 0);
  A_STORE_RLX(&A.running, 1);
  if (audio_thread_start(&A.thread, mixer_thread, NULL, "enclave-mix") != 0) {
    audio_logf(AUDIO_LOG_ERROR, "audio: cannot start the mixer thread\n");
    A_STORE_RLX(&A.running, 0);
    return -1;
  }
  return 0;
}

void audio_shutdown(void) {
  A_STORE_RLX(&A.running, 0);
  audio_dsbridge_reset();
  if (!A.ready) return;
  if (!A.offline) {
    audio_thread_join(&A.thread);
    audio_backend_close();
  }
  core_free();
}

int audio_is_initialised(void) { return A.ready; }
int audio_device_rate(void) { return A.ready ? A.rate : 0; }
int audio_device_channels(void) { return A.ready ? A.channels : 0; }

/* ====================================================================== */
/* Banks                                                                  */
/* ====================================================================== */
int audio_bank_open(const char *path) {
  xwc_bank *b = NULL;
  int slot = AUDIO_INVALID, i;
  if (!path || !path[0]) return AUDIO_INVALID;
  if (xwc_open(path, &b) != 0) return AUDIO_INVALID;
  audio_mutex_lock(&A.bank_lock);
  for (i = 0; i < AUDIO_MAX_BANKS; i++)
    if (!A.banks[i]) { slot = i; break; }
  if (slot >= 0) {
    A.banks[slot] = b;
    A.bank_closing[slot] = 0;
  }
  audio_mutex_unlock(&A.bank_lock);
  if (slot < 0) {
    audio_logf(AUDIO_LOG_ERROR, "audio: bank table full (%d banks)\n",
               (int)AUDIO_MAX_BANKS);
    xwc_close(b);
    return AUDIO_INVALID;
  }
  audio_logf(AUDIO_LOG_INFO, "audio: bank %d opened: %s (v%u, %u samples)\n", slot,
             path, b->version, b->sample_count);
  return slot;
}

void audio_bank_close(int bank) {
  int i, waited;
  if (bank < 0 || bank >= AUDIO_MAX_BANKS) return;
  A_STORE_REL(&A.bank_closing[bank], 1);
  /* ask every voice using the bank to stop, then give the mixer thread a
   * bounded moment to release its stream before freeing the container */
  for (i = 0; i < AUDIO_MAX_VOICES; i++)
    if (A.voices[i].bank_slot == bank) A_STORE_REL(&A.voices[i].stop, 1);
  for (waited = 0; waited < 250; waited++) {
    int busy = 0;
    for (i = 0; i < AUDIO_MAX_VOICES; i++)
      if (A.voices[i].bank_slot == bank && A.voices[i].stream) busy = 1;
    if (!busy) break;
    audio_sleep_ms(1);
  }
  audio_mutex_lock(&A.bank_lock);
  if (A.banks[bank]) {
    xwc_close(A.banks[bank]);
    A.banks[bank] = NULL;
  }
  audio_mutex_unlock(&A.bank_lock);
  A_STORE_REL(&A.bank_closing[bank], 0);
}

int audio_bank_count(void) {
  int i, n = 0;
  for (i = 0; i < AUDIO_MAX_BANKS; i++)
    if (A.banks[i]) n++;
  return n;
}

int audio_bank_samples(int bank) {
  if (bank < 0 || bank >= AUDIO_MAX_BANKS || !A.banks[bank]) return 0;
  return (int)A.banks[bank]->sample_count;
}

const char *audio_bank_sample_name(int bank, int index) {
  if (bank < 0 || bank >= AUDIO_MAX_BANKS || !A.banks[bank]) return "";
  return xwc_sample_name(A.banks[bank], index);
}

const char *audio_bank_path(int bank) {
  if (bank < 0 || bank >= AUDIO_MAX_BANKS || !A.banks[bank]) return "";
  return A.banks[bank]->path;
}

int audio_sound_id(int bank, int index) {
  if (bank < 0 || bank >= AUDIO_MAX_BANKS || index < 0) return AUDIO_INVALID;
  return (int)(((uint32_t)bank << 24) | ((uint32_t)index & 0xFFFFFFu));
}
int audio_sound_bank(int sound_id) { return (int)(((uint32_t)sound_id) >> 24); }
int audio_sound_index(int sound_id) {
  return (int)(((uint32_t)sound_id) & 0xFFFFFFu);
}

static xwc_bank *bank_of(int sound_id, int *index_out) {
  uint32_t bank = ((uint32_t)sound_id) >> 24;
  uint32_t idx = ((uint32_t)sound_id) & 0xFFFFFFu;
  if (bank >= AUDIO_MAX_BANKS) return NULL;
  if (!A.banks[bank]) return NULL;
  if (idx >= A.banks[bank]->sample_count) return NULL;
  if (index_out) *index_out = (int)idx;
  return A.banks[bank];
}

int audio_sound_rate(int sound_id) {
  int idx;
  xwc_bank *b = bank_of(sound_id, &idx);
  if (!b) return 0;
  if (xwc_sample_parse_vorbis(b, idx) != 0) return 0;
  return (int)b->samples[idx].rate;
}

int audio_sound_channels(int sound_id) {
  int idx;
  xwc_bank *b = bank_of(sound_id, &idx);
  if (!b) return 0;
  if (xwc_sample_parse_vorbis(b, idx) != 0) return 0;
  return (int)b->samples[idx].channels;
}

int audio_sound_frames(int sound_id) {
  int idx;
  xwc_bank *b = bank_of(sound_id, &idx);
  if (!b) return 0;
  return (int)b->samples[idx].frames;
}

float audio_sound_seconds(int sound_id) {
  int idx;
  xwc_bank *b = bank_of(sound_id, &idx);
  if (!b) return 0.0f;
  if (xwc_sample_parse_vorbis(b, idx) != 0) return 0.0f;
  if (!b->samples[idx].frames || !b->samples[idx].rate) return 0.0f;
  return (float)b->samples[idx].frames / (float)b->samples[idx].rate;
}

int audio_sound_find(int bank_hint, const char *name) {
  int i, idx;
  if (!name) return AUDIO_INVALID;
  for (i = 0; i < AUDIO_MAX_BANKS; i++) {
    if (!A.banks[i]) continue;
    if (bank_hint >= 0 && i != bank_hint) continue;
    idx = xwc_find_sample(A.banks[i], name);
    if (idx >= 0) return audio_sound_id(i, idx);
  }
  return AUDIO_INVALID;
}

/* ====================================================================== */
/* 3D                                                                     */
/* ====================================================================== */
void audio_listener_default(audio_listener *l) {
  if (!l) return;
  memset(l, 0, sizeof *l);
  l->fz = -1.0f;
  l->uy = 1.0f;
  l->min_distance = 1.0f;
  l->max_distance = 100.0f;
  l->rolloff = 1.0f;
}

void audio_listener_set(const audio_listener *l) {
  if (!l) return;
  A.listener = *l;
  if (A.listener.min_distance < 0.0f) A.listener.min_distance = 0.0f;
  if (A.listener.max_distance <= A.listener.min_distance)
    A.listener.max_distance = A.listener.min_distance + 0.001f;
  if (A.listener.rolloff < 0.0f) A.listener.rolloff = 0.0f;
}

void audio_listener_set_simple(float px, float py, float pz, float fx, float fy,
                               float fz) {
  audio_listener l;
  audio_listener_default(&l);
  l.px = px; l.py = py; l.pz = pz;
  l.fx = fx; l.fy = fy; l.fz = fz;
  l.ux = 0.0f; l.uy = 1.0f; l.uz = 0.0f;
  audio_listener_set(&l);
}

void audio_listener_get(audio_listener *out) {
  if (out) *out = A.listener;
}

/* Equal-power pan + inverse-distance attenuation, DirectSound3D flavoured. */
static void spatialise(const audio_listener *L, float x, float y, float z,
                       float *gain_l, float *gain_r) {
  float dx, dy, dz, dist, att, pan, angle;
  float rx, ry, rz, dot, flen, rlen;
  dx = x - L->px; dy = y - L->py; dz = z - L->pz;
  dist = (float)sqrt((double)(dx * dx + dy * dy + dz * dz));
  if (dist <= L->min_distance || L->rolloff <= 0.0f) {
    att = 1.0f;
  } else {
    float d = dist;
    if (d > L->max_distance) d = L->max_distance;
    att = L->min_distance /
          (L->min_distance + L->rolloff * (d - L->min_distance));
    att = clampf(att, 0.0f, 1.0f);
  }
  /* right = normalise(cross(forward, up)) */
  rx = L->fy * L->uz - L->fz * L->uy;
  ry = L->fz * L->ux - L->fx * L->uz;
  rz = L->fx * L->uy - L->fy * L->ux;
  flen = (float)sqrt((double)(L->fx * L->fx + L->fy * L->fy + L->fz * L->fz));
  rlen = (float)sqrt((double)(rx * rx + ry * ry + rz * rz));
  if (flen < 1e-6f || rlen < 1e-6f) {
    *gain_l = att;
    *gain_r = att;
    return;
  }
  rx /= rlen; ry /= rlen; rz /= rlen;
  dot = (dist > 1e-6f) ? (dx * rx + dy * ry + dz * rz) / dist : 0.0f;
  pan = clampf(dot, -1.0f, 1.0f);
  angle = (pan + 1.0f) * 0.7853982f;   /* (pan + 1) * pi/4 */
  *gain_l = (float)cos((double)angle) * att;
  *gain_r = (float)sin((double)angle) * att;
}

/* ====================================================================== */
/* Voice slots and the command ring                                       */
/* ====================================================================== */
static uint32_t voice_handle(int slot) {
  return ((A.voices[slot].gen & 0xFFFFFFu) << 8) | (uint32_t)slot;
}
static int handle_slot(uint32_t h) { return (int)(h & 0xFFu); }
static uint32_t handle_gen(uint32_t h) { return h >> 8; }

static int voice_alloc(void) {
  int i;
  for (i = 0; i < AUDIO_MAX_VOICES; i++) {
    uint32_t expect = VOICE_FREE;
    if (A_CAS(&A.voices[i].state, &expect, VOICE_PENDING)) {
      A.voices[i].gen = (A.voices[i].gen + 1u) & 0xFFFFFFu;
      A.voices[i].stream = NULL;
      A.voices[i].stop = 0;
      A.voices[i].bank_slot = -1;
      A.voices[i].frames_out = 0;
      A.voices[i].total_out = 0;
      return i;
    }
  }
  return -1;
}

static int cmd_push(const audio_cmd *c) {
  uint32_t w = A.cmd_w;
  uint32_t r = A_LOAD_ACQ(&A.cmd_r);
  if (w - r >= CMD_RING) return 0;
  A.cmds[w & (CMD_RING - 1)] = *c;
  A_STORE_REL(&A.cmd_w, w + 1);
  return 1;
}

static int play_common(int sound_id, float volume, float pan, int loop,
                       int use3d, float x, float y, float z) {
  int slot;
  audio_cmd c;
  if (!A.ready) {
    if (audio_offline_start(48000, 2) != 0) return AUDIO_INVALID;
  }
  slot = voice_alloc();
  if (slot < 0) return AUDIO_INVALID;
  memset(&c, 0, sizeof c);
  c.slot = (uint32_t)slot;
  c.gen = A.voices[slot].gen;
  c.sound_id = sound_id;
  c.volume = volume;
  c.pan = pan;
  c.loop = loop ? 1 : 0;
  c.use3d = use3d ? 1 : 0;
  c.x = x; c.y = y; c.z = z;
  if (!cmd_push(&c)) {
    A.voices[slot].state = VOICE_FREE;
    A.stats.commands_dropped++;
    return AUDIO_INVALID;
  }
  return (int)voice_handle(slot);
}

int audio_play(int sound_id, float volume, float pan, int loop) {
  return play_common(sound_id, volume, pan, loop, 0, 0.0f, 0.0f, 0.0f);
}

int audio_play_3d(int sound_id, float x, float y, float z, float volume,
                  int loop) {
  return play_common(sound_id, volume, 0.0f, loop, 1, x, y, z);
}

void audio_stop(int voice) {
  int slot = handle_slot((uint32_t)voice);
  uint32_t gen = handle_gen((uint32_t)voice);
  if (voice < 0 || slot >= AUDIO_MAX_VOICES) return;
  if (A.voices[slot].gen != gen) return;             /* stale handle */
  A_STORE_REL(&A.voices[slot].stop, 1);
}

void audio_stop_all(void) {
  int i;
  for (i = 0; i < AUDIO_MAX_VOICES; i++)
    if (A.voices[i].state != VOICE_FREE) A_STORE_REL(&A.voices[i].stop, 1);
}

int audio_voice_active(int voice) {
  int slot = handle_slot((uint32_t)voice);
  if (voice < 0 || slot >= AUDIO_MAX_VOICES) return 0;
  if (A.voices[slot].gen != handle_gen((uint32_t)voice)) return 0;
  return A_LOAD_ACQ(&A.voices[slot].state) == VOICE_ACTIVE;
}

float audio_voice_position(int voice) {
  int slot = handle_slot((uint32_t)voice);
  if (voice < 0 || slot >= AUDIO_MAX_VOICES) return 0.0f;
  if (!A.voices[slot].total_out) return 0.0f;
  return clampf((float)A.voices[slot].frames_out /
                    (float)A.voices[slot].total_out, 0.0f, 1.0f);
}

void audio_set_master_volume(float v) { A.master = clampf(v, 0.0f, 2.0f); }
float audio_get_master_volume(void) { return A.master; }

void audio_update(void) {
  int i, active = 0;
  uint32_t pend;
  for (i = 0; i < AUDIO_MAX_VOICES; i++) {
    uint32_t st = A_LOAD_ACQ(&A.voices[i].state);
    if (st == VOICE_ACTIVE || st == VOICE_PENDING) active++;
  }
  pend = A_LOAD_ACQ(&A.cmd_w) - A_LOAD_ACQ(&A.cmd_r);
  A.stats.active_voices = active;
  A.stats.pending_commands = (int32_t)pend;
}

/* ====================================================================== */
/* Mixer                                                                  */
/* ====================================================================== */
static void voice_release(audio_voice *v, int finished) {
  if (v->stream) {
    xwc_stream_close(v->stream);
    v->stream = NULL;
  }
  v->bank_slot = -1;
  if (finished) A.stats.voices_finished++;
  A_STORE_REL(&v->state, VOICE_DONE);
}

static void process_commands(void) {
  uint32_t r = A.cmd_r;
  uint32_t w = A_LOAD_ACQ(&A.cmd_w);
  while (r != w) {
    audio_cmd *c = &A.cmds[r & (CMD_RING - 1)];
    int slot = (int)c->slot;
    A_STORE_REL(&A.cmd_r, r + 1);
    r++;
    if (slot >= 0 && slot < AUDIO_MAX_VOICES) {
      audio_voice *v = &A.voices[slot];
      int bank = audio_sound_bank(c->sound_id);
      int idx = audio_sound_index(c->sound_id);
      xwc_stream *s = NULL;
      if (v->gen != c->gen) continue;                 /* slot was recycled */
      if (A_LOAD_ACQ(&v->stop)) {                     /* stopped before open */
        A_STORE_REL(&v->state, VOICE_DONE);
        continue;
      }
      if (bank >= 0 && bank < AUDIO_MAX_BANKS && !A.bank_closing[bank] &&
          A.banks[bank] && idx >= 0 &&
          (uint32_t)idx < A.banks[bank]->sample_count) {
        audio_mutex_lock(&A.bank_lock);
        if (A.banks[bank] && !A.bank_closing[bank])
          s = xwc_stream_open(A.banks[bank], idx, A.rate);
        audio_mutex_unlock(&A.bank_lock);
      }
      if (!s) {
        A.stats.voices_failed++;
        A_STORE_REL(&v->state, VOICE_DONE);
        continue;
      }
      xwc_stream_set_loop(s, c->loop ? 1 : 0);
      v->stream = s;
      v->bank_slot = bank;
      v->sample = idx;
      v->sound_id = c->sound_id;
      v->loop = c->loop;
      v->use3d = c->use3d;
      v->volume = clampf(c->volume, 0.0f, 1.0f);
      v->pan = clampf(c->pan, -1.0f, 1.0f);
      v->x = c->x; v->y = c->y; v->z = c->z;
      v->frames_out = 0;
      {
        int src_rate = xwc_stream_src_rate(s);
        int total_src = xwc_stream_total_frames(s);
        if (src_rate > 0 && total_src > 0)
          v->total_out = (uint32_t)((int64_t)total_src * A.rate / src_rate);
        else
          v->total_out = 0;
      }
      A.stats.voices_started++;
      A_STORE_REL(&v->state, VOICE_ACTIVE);           /* publish last */
    }
  }
}

static void compute_gains(audio_voice *v) {
  float gl, gr;
  float master = A.master;
  if (v->use3d) {
    spatialise(&A.listener, v->x, v->y, v->z, &gl, &gr);
    gl *= v->volume * master;
    gr *= v->volume * master;
  } else {
    float angle = (v->pan + 1.0f) * 0.7853982f;
    gl = (float)cos((double)angle) * v->volume * master;
    gr = (float)sin((double)angle) * v->volume * master;
  }
  v->gain_l = (int32_t)(clampf(gl, 0.0f, 2.0f) * 32768.0f);
  v->gain_r = (int32_t)(clampf(gr, 0.0f, 2.0f) * 32768.0f);
}

/* ---- guest PCM (waveOut) resampling into the mix ---------------------- */
static void gp_render(int32_t *ml, int32_t *mr, int frames) {
  audio_guest_pcm *g = &A.gpcm;
  int produced = 0;
  if (!A.gpcm_lock_ok) return;
  audio_mutex_lock(&A.gpcm_lock);
  if (!g->open || g->paused || !A.gp_buf) {
    audio_mutex_unlock(&A.gpcm_lock);
    return;
  }
  A.gp_step_q16 = (uint32_t)(((uint64_t)g->rate << 16) / (uint32_t)A.rate);
  if (A.gp_step_q16 == 0) A.gp_step_q16 = 1;

  while (produced < frames) {
    int idx = (int)(A.gp_pos_q16 >> 16);
    uint32_t frac = A.gp_pos_q16 & 0xFFFFu;
    if (idx + 1 >= A.gp_len) {
      int consumed = idx > A.gp_len ? A.gp_len : idx;
      int keep = A.gp_len - consumed;
      if (consumed > 0) {
        if (keep > 0)
          memmove(A.gp_buf, A.gp_buf + consumed * 2,
                  (size_t)keep * 2 * sizeof(int16_t));
        A.gp_len = keep;
        A.gp_pos_q16 -= (uint32_t)consumed << 16;
        g->src_consumed += (uint32_t)consumed;
      }
      if (A.gp_len + 32 < A.gp_cap) {
        uint32_t got = audio_ring_read(&A.gpcm_ring, A.gp_buf + A.gp_len * 2,
                                       (uint32_t)(A.gp_cap - A.gp_len));
        A.gp_len += (int)got;
      }
      idx = (int)(A.gp_pos_q16 >> 16);
      frac = A.gp_pos_q16 & 0xFFFFu;
      if (idx + 1 >= A.gp_len) {
        /* starved: hold the last frame (no click), then keep silent */
        ml[produced] += A.gp_last_l;
        mr[produced] += A.gp_last_r;
        produced++;
        A.gp_pos_q16 += A.gp_step_q16;
        continue;
      }
    }
    {
      int32_t l0 = A.gp_buf[idx * 2 + 0];
      int32_t r0 = A.gp_buf[idx * 2 + 1];
      if (frac == 0) {
        A.gp_last_l = l0;
        A.gp_last_r = r0;
        ml[produced] += l0;
        mr[produced] += r0;
      } else {
        int32_t l1 = A.gp_buf[(idx + 1) * 2 + 0];
        int32_t r1 = A.gp_buf[(idx + 1) * 2 + 1];
        ml[produced] +=
            l0 + (int32_t)(((int64_t)(l1 - l0) * (int64_t)frac) >> 16);
        mr[produced] +=
            r0 + (int32_t)(((int64_t)(r1 - r0) * (int64_t)frac) >> 16);
        A.gp_last_l = l0;
        A.gp_last_r = r0;
      }
    }
    produced++;
    A.gp_pos_q16 += A.gp_step_q16;
  }

  /* fire the done callbacks for fully consumed blocks */
  while (g->head != g->tail) {
    uint32_t slot = g->head & (GP_DESC - 1);
    if (g->end[slot] > g->src_consumed) break;
    if (g->done_fn) g->done_fn(g->tag[slot], g->done_user);
    g->head++;
  }
  audio_mutex_unlock(&A.gpcm_lock);
}

/* Render `frames` frames into A.out_pcm (interleaved, A.channels wide). */
static int render_mix(int frames) {
  int i, n;
  if (A_LOAD_ACQ(&A.in_render)) return 0;
  A_STORE_REL(&A.in_render, 1);
  memset(A.mix_l, 0, (size_t)frames * sizeof(int32_t));
  memset(A.mix_r, 0, (size_t)frames * sizeof(int32_t));

  /* --- decoded Vorbis voices --- */
  for (i = 0; i < AUDIO_MAX_VOICES; i++) {
    audio_voice *v = &A.voices[i];
    uint32_t st = A_LOAD_ACQ(&v->state);
    int got;
    if (st == VOICE_DONE) {
      /* the guest thread also reclaims these in audio_update(); doing it here
       * too means a guest that forgets audio_update() cannot leak slots */
      A_STORE_REL(&v->state, VOICE_FREE);
      continue;
    }
    if (st != VOICE_ACTIVE) continue;
    if (A_LOAD_ACQ(&v->stop) || !v->stream) { voice_release(v, 0); continue; }
    compute_gains(v);
    got = xwc_stream_read(v->stream, A.voice_pcm, frames);
    if (got <= 0) { voice_release(v, 1); continue; }
    {
      int32_t gl = v->gain_l, gr = v->gain_r;
      for (n = 0; n < got; n++) {
        A.mix_l[n] += (int32_t)(((int32_t)A.voice_pcm[n * 2 + 0] * gl) >> 15);
        A.mix_r[n] += (int32_t)(((int32_t)A.voice_pcm[n * 2 + 1] * gr) >> 15);
      }
    }
    v->frames_out += (uint32_t)got;
    if (got < frames) voice_release(v, 1);   /* end of a non-looping sample */
  }

  /* --- guest PCM from the waveOut emulation --- */
  gp_render(A.mix_l, A.mix_r, frames);

  /* --- the engine's own DirectSound buffers (port/com shim -> bridge) ---
   * CSoundSystem software-mixes into guest DirectSound rings; the bridge is
   * the "sound card" that plays them, in the same pass as everything else. */
  audio_dsbridge_render(A.mix_l, A.mix_r, frames);

  /* --- to interleaved s16 / mono --- */
  if (A.channels == 1) {
    for (n = 0; n < frames; n++)
      A.out_pcm[n] = clip16((A.mix_l[n] + A.mix_r[n]) / 2);
  } else {
    for (n = 0; n < frames; n++) {
      A.out_pcm[n * 2 + 0] = clip16(A.mix_l[n]);
      A.out_pcm[n * 2 + 1] = clip16(A.mix_r[n]);
    }
  }
  A.stats.frames_rendered += (uint32_t)frames;
  A_STORE_REL(&A.in_render, 0);
  return frames;
}

int audio_render_offline(int16_t *dst, int frames) {
  int done = 0;
  if (!A.ready || !dst) return 0;
  while (done < frames) {
    int chunk = frames - done;
    int i, ch = A.channels;
    if (chunk > A.period) chunk = A.period;
    process_commands();
    render_mix(chunk);
    for (i = 0; i < chunk * ch; i++) dst[done * ch + i] = A.out_pcm[i];
    done += chunk;
  }
  return done;
}

/* ====================================================================== */
/* Mixer thread                                                           */
/* ====================================================================== */
static void mixer_thread(void *arg) {
  uint64_t next;
  (void)arg;
  audio_thread_set_audio_priority();
  next = audio_time_us();
  while (A_LOAD_RLX(&A.running)) {
    uint64_t now;
    if (A_LOAD_RLX(&A.paused)) {
      audio_sleep_ms(5);
      next = audio_time_us();
      continue;
    }
    process_commands();
    audio_backend_tick();
    render_mix(A.period);
    if (!A.offline && audio_backend_ok()) {
      uint32_t wrote = audio_backend_write(A.out_pcm, (uint32_t)A.period);
      if (wrote < (uint32_t)A.period)
        A.stats.decode_dropped += (uint32_t)A.period - wrote;
    }
    A.stats.underruns = audio_backend_underruns();
    A.stats.stream_restarts = audio_backend_restarts();

    next += (uint64_t)AUDIO_PERIOD_MS * 1000ull;
    now = audio_time_us();
    if (next > now) {
      uint64_t us = next - now;
      if (us >= 2000) audio_sleep_ms((unsigned)(us / 1000) - 1);
      else if (us > 200) audio_sleep_ms(1);
      else audio_yield();
    } else if (now - next > 200000ull) {
      next = now;            /* fell far behind (suspended): resynchronise */
    }
  }
}

/* ====================================================================== */
/* Pause / resume                                                         */
/* ====================================================================== */
void audio_pause(void) {
  A_STORE_RLX(&A.paused, 1);
  audio_backend_pause(1);
}
void audio_resume(void) {
  audio_backend_pause(0);
  A_STORE_RLX(&A.paused, 0);
}
int audio_paused(void) { return A_LOAD_RLX(&A.paused); }

/* ====================================================================== */
/* Stats                                                                  */
/* ====================================================================== */
void audio_get_stats(audio_stats *out) {
  if (!out) return;
  *out = A.stats;
  out->backend_ok = audio_backend_ok();
  out->backend_rate = audio_backend_rate();
  out->backend_channels = audio_backend_channels();
  if (A.gpcm_lock_ok) audio_mutex_lock(&A.gpcm_lock);
  out->guest_pcm_frames = A.gpcm.src_consumed;
  out->guest_pcm_dropped = A.gpcm.dropped_frames;
  if (A.gpcm_lock_ok) audio_mutex_unlock(&A.gpcm_lock);
}

/* ====================================================================== */
/* Guest PCM feed (winmm)                                                 */
/* ====================================================================== */
audio_guest_pcm *audio_core_guest_pcm(void) { return &A.gpcm; }

int audio_guest_pcm_open(int rate, int channels, int bits) {
  if (!A.ready) {
    if (audio_init(48000, 2) != 0) return -1;
  }
  /* waveOut (Bink) is one of the engine's two audio paths; if it moves before
   * DirectSound does, this is where the DirectSound bridge gets installed */
  audio_dsbridge_install();
  if (rate <= 0 || channels < 1 || channels > 2 || (bits != 8 && bits != 16))
    return -1;
  if (!A.gpcm_lock_ok) return -1;
  audio_mutex_lock(&A.gpcm_lock);
  if (A.gpcm_ring.cap) audio_ring_free(&A.gpcm_ring);
  /* two seconds of stereo frames: enough for a few large waveOut buffers */
  if (audio_ring_init(&A.gpcm_ring, (uint32_t)rate * 2u, 2) != 0) {
    audio_mutex_unlock(&A.gpcm_lock);
    return -1;
  }
  {
    audio_guest_pcm_done_fn fn = A.gpcm.done_fn;
    void *user = A.gpcm.done_user;
    memset(&A.gpcm, 0, sizeof A.gpcm);
    A.gpcm.done_fn = fn;
    A.gpcm.done_user = user;
  }
  A.gpcm.open = 1;
  A.gpcm.rate = rate;
  A.gpcm.channels = channels;
  A.gpcm.bits = bits;
  A.gp_len = 0;
  A.gp_pos_q16 = 0;
  A.gp_last_l = A.gp_last_r = 0;
  audio_mutex_unlock(&A.gpcm_lock);
  audio_logf(AUDIO_LOG_INFO, "audio: guest PCM (waveOut) %d Hz, %d ch, %d bit\n",
             rate, channels, bits);
  return 0;
}

void audio_guest_pcm_close(void) {
  audio_guest_pcm_done_fn fn;
  void *user;
  if (!A.gpcm_lock_ok) return;
  audio_mutex_lock(&A.gpcm_lock);
  fn = A.gpcm.done_fn;
  user = A.gpcm.done_user;
  A.gpcm.open = 0;
  audio_ring_free(&A.gpcm_ring);
  memset(&A.gpcm, 0, sizeof A.gpcm);
  A.gpcm.done_fn = fn;
  A.gpcm.done_user = user;
  A.gp_len = 0;
  audio_mutex_unlock(&A.gpcm_lock);
}

void audio_guest_pcm_set_done_callback(audio_guest_pcm_done_fn fn, void *user) {
  A.gpcm.done_fn = fn;
  A.gpcm.done_user = user;
}

int audio_guest_pcm_queue(const void *pcm, int frames, void *tag) {
  audio_guest_pcm *g = &A.gpcm;
  uint32_t accepted = 0;
  int result;
  if (!A.gpcm_lock_ok) return 0;
  audio_mutex_lock(&A.gpcm_lock);
  if (!g->open || !pcm || frames <= 0) {
    audio_mutex_unlock(&A.gpcm_lock);
    return 0;
  }
  while ((int)accepted < frames) {
    int chunk = frames - (int)accepted;
    uint32_t wrote;
    int i;
    if (chunk > GP_SCRATCH_FRAMES) chunk = GP_SCRATCH_FRAMES;
    if (g->bits == 16) {
      const int16_t *src = (const int16_t *)pcm;
      if (g->channels == 2) {
        memcpy(A.gp_scratch, src + (size_t)accepted * 2,
               (size_t)chunk * 2 * sizeof(int16_t));
      } else {
        for (i = 0; i < chunk; i++) {
          int16_t v = src[accepted + (size_t)i];
          A.gp_scratch[i * 2 + 0] = v;
          A.gp_scratch[i * 2 + 1] = v;
        }
      }
    } else {
      const uint8_t *src = (const uint8_t *)pcm;
      if (g->channels == 2) {
        for (i = 0; i < chunk * 2; i++)
          A.gp_scratch[i] = (int16_t)(((int)src[(size_t)accepted * 2 + i] - 128) << 8);
      } else {
        for (i = 0; i < chunk; i++) {
          int16_t v = (int16_t)(((int)src[accepted + (size_t)i] - 128) << 8);
          A.gp_scratch[i * 2 + 0] = v;
          A.gp_scratch[i * 2 + 1] = v;
        }
      }
    }
    wrote = audio_ring_write(&A.gpcm_ring, A.gp_scratch, (uint32_t)chunk);
    accepted += wrote;
    if (wrote < (uint32_t)chunk) break;
  }
  if (accepted == 0) {
    g->dropped_frames += (uint32_t)frames;
    audio_mutex_unlock(&A.gpcm_lock);
    return 0;
  }
  /* register this block's end position for the done callback */
  if (g->tail - g->head >= GP_DESC) {
    if (g->done_fn) g->done_fn(g->tag[g->head & (GP_DESC - 1)], g->done_user);
    g->head++;
  }
  {
    uint32_t slot = g->tail & (GP_DESC - 1);
    uint32_t prev_end = (g->tail == g->head)
                            ? g->src_consumed
                            : g->end[(g->tail - 1) & (GP_DESC - 1)];
    g->tag[slot] = tag;
    g->end[slot] = prev_end + accepted;
    g->tail++;
  }
  if (accepted < (uint32_t)frames) g->dropped_frames += (uint32_t)frames - accepted;
  result = (int)accepted;
  audio_mutex_unlock(&A.gpcm_lock);
  return result;
}

void audio_guest_pcm_flush(void) {
  audio_guest_pcm *g = &A.gpcm;
  int ch = g->channels;
  if (!A.gpcm_lock_ok) return;
  audio_mutex_lock(&A.gpcm_lock);
  ch = g->channels;
  if (A.gpcm_ring.cap) audio_ring_free(&A.gpcm_ring);
  A.gp_len = 0;
  A.gp_pos_q16 = 0;
  A.gp_last_l = A.gp_last_r = 0;
  g->src_consumed = 0;
  while (g->head != g->tail) {
    if (g->done_fn) g->done_fn(g->tag[g->head & (GP_DESC - 1)], g->done_user);
    g->head++;
  }
  if (g->open) audio_ring_init(&A.gpcm_ring, (uint32_t)g->rate * 2u,
                               ch == 2 ? 2u : 2u);
  audio_mutex_unlock(&A.gpcm_lock);
}

void audio_guest_pcm_pause(int paused) {
  if (!A.gpcm_lock_ok) return;
  audio_mutex_lock(&A.gpcm_lock);
  A.gpcm.paused = paused ? 1 : 0;
  audio_mutex_unlock(&A.gpcm_lock);
}
int audio_guest_pcm_rate(void) { return A.gpcm.open ? A.gpcm.rate : 0; }
int audio_guest_pcm_channels(void) { return A.gpcm.open ? A.gpcm.channels : 0; }

int audio_guest_pcm_free_frames(void) {
  int n = 0;
  if (!A.gpcm_lock_ok) return 0;
  audio_mutex_lock(&A.gpcm_lock);
  if (A.gpcm.open && A.gpcm_ring.cap) n = (int)audio_ring_space(&A.gpcm_ring);
  audio_mutex_unlock(&A.gpcm_lock);
  return n;
}
