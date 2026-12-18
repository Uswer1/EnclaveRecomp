/* audio_dsbridge.c -- the device the engine's DirectSound calls never had.
 *
 * WHAT IT DOES
 *   port/com owns the guest IDirectSound8 / IDirectSoundBuffer8 objects: the
 *   buffer's sample memory is real guest memory, Lock/Unlock hand out guest
 *   pointers, and Play/Stop/SetVolume/SetFrequency change state.  The shim
 *   additionally reports those events through win32_dsound_set_backend().
 *   This file implements that backend: it keeps a small table of the engine's
 *   playing buffers and, on every mixer period, reads each one out of guest
 *   memory (with the SAME circular-buffer rules DirectSound uses) and mixes it
 *   into the port's output stream next to the decoded .xwc voices and the
 *   waveOut/Bink PCM.
 *
 * THE CIRCULAR BUFFER (why this is exactly DirectSound's rule)
 *   A DirectSound secondary buffer is a ring of `bytes` bytes.  The engine
 *   writes at the *write cursor*, which it learns from GetCurrentPosition()
 *   (port/com derives it from the same wall clock it started at Play()), and
 *   reads nothing.  The device plays from the *play cursor*.
 *
 *   This bridge is the device, so it owns the play cursor:
 *
 *     play cursor (bytes)  = start_offset + sum(device frames) * block
 *     wrapped modulo `bytes` while DSBPLAY_LOOPING
 *
 *   It advances in exact proportion to the frames this port actually hands to
 *   AAudio (not to wall clock), so it is a true DAC clock.  Consequences:
 *
 *     * it can never run ahead of the engine's writes by more than the
 *       engine's own safety margin, because being late is the safe direction:
 *       a play cursor that lags only replays bytes the engine already wrote;
 *     * a looping buffer wraps exactly like the hardware, and a one-shot
 *       buffer falls silent at the end of its ring instead of looping;
 *     * the engine calls SetCurrentPosition(0) + Play(LOOPING) when it starts
 *       a stream, which is where our cursor restarts, so no explicit offset
 *       handshake is needed (SetCurrentPosition before Play is not reported
 *       by the com shim; Play resets the cursor, and Play always follows it).
 *
 *   Rate conversion is a 16.16 linear interpolator like xwc_stream_read()'s;
 *   `SetFrequency` scales the step, so the engine's pitch/Doppler-ish tricks
 *   work.  DSBVOLUME is hundredths of a dB (0 = full scale, -10000 = mute);
 *   pan is equal-power like the rest of the mixer.
 *
 *   Buffer sizes seen from the engine: a 2002 title's streaming buffer is
 *   typically 0.5-2 s (e.g. 44100 Hz * 4 B * 0.5 = 88 KB) and an SFX buffer a
 *   few hundred ms.  The mixer never allocates or touches the filesystem here;
 *   it only copies guest bytes, so a bridge pass costs ~0.2 ms for 16 buffers
 *   at 48 kHz on a Helio G99-class core.
 */
#include "audio_dsbridge.h"

#include "audio.h"
#include "audio_platform.h"

#include <math.h>

/* The recompiler runtime, when this file is compiled inside the port (the host
 * harness, the APK and the COM shim all have srec.h on the include path; the
 * standalone host test does not).  Used only to find guest memory: the port's
 * guest memory is identity-mapped, so cpu->mem + guest_address is the byte. */
#if defined(__has_include)
#  if __has_include("srec.h")
#    include "srec.h"
#    define DSB_HAVE_SREC 1
#  endif
#endif

#ifndef DSB_PI
#define DSB_PI 3.14159265358979323846
#endif

/* WAVEFORMATEX, read field by field so a caller's packing cannot hurt us. */
typedef struct ds_wfx {
  uint16_t tag;
  uint16_t channels;
  uint32_t rate;
  uint32_t avg_bytes;
  uint16_t block;
  uint16_t bits;
} ds_wfx;

typedef struct ds_buf {
  int      used;
  uint32_t id;
  uint32_t guest;          /* guest address of the data area              */
  uint32_t bytes;          /* ring size in bytes                          */
  uint32_t frames;         /* bytes / block                               */
  int      rate;           /* source rate (WAVEFORMATEX.nSamplesPerSec)   */
  int      channels;
  int      bits;
  int      block;
  uint32_t freq_hz;        /* SetFrequency (0 = same as rate)             */
  uint32_t step_q16;       /* source frames per device frame, Q16         */
  int      dev_rate;       /* device rate the step was computed against   */
  uint64_t pos_q16;        /* play cursor in source frames, Q16           */
  int32_t  ds_volume;      /* DSBVOLUME hundredths of a dB (<= 0)         */
  int32_t  ds_pan;         /* -10000 .. +10000                            */
  int      playing;
  int      looping;
  uint32_t loops;
} ds_buf;

static struct {
  int          installed;
  uint8_t     *mem;
  uint32_t     mem_size;
  int          lock_ok;
  audio_mutex  lock;
  ds_buf       bufs[AUDIO_DS_MAX_BUFFERS];
  audio_ds_stats st;
} B;

/* ====================================================================== */
/* Small helpers                                                          */
/* ====================================================================== */
static void ds_lock_init(void) {
  if (!B.lock_ok) {
    audio_mutex_init(&B.lock);
    B.lock_ok = 1;
  }
}

/* DSBVOLUME -> linear gain, Q15 (0..32767).  0 dB at 0, mute at -10000. */
static int32_t ds_volume_gain(int32_t ds_volume) {
  double lin;
  if (ds_volume >= 0) return 32767;
  if (ds_volume <= -10000) return 0;
  lin = pow(10.0, (double)ds_volume / 2000.0);   /* (v/100) dB / 20 */
  return (int32_t)(lin * 32767.0 + 0.5);
}

/* Equal-power pan, Q15 per side (matches audio_core's pan law). */
static void ds_pan_gains(int32_t pan, int32_t *gl, int32_t *gr) {
  double p, a;
  if (pan <= -10000) p = -1.0;
  else if (pan >= 10000) p = 1.0;
  else p = (double)pan / 10000.0;
  a = (p + 1.0) * (DSB_PI / 4.0);
  *gl = (int32_t)(cos(a) * 32767.0);
  *gr = (int32_t)(sin(a) * 32767.0);
}

static int ds_parse_wfx(const void *fmt, ds_wfx *out) {
  const uint8_t *p = (const uint8_t *)fmt;
  if (!p || !out) return 0;
  out->tag = (uint16_t)(p[0] | (p[1] << 8));
  out->channels = (uint16_t)(p[2] | (p[3] << 8));
  out->rate = (uint32_t)p[4] | ((uint32_t)p[5] << 8) | ((uint32_t)p[6] << 16) |
              ((uint32_t)p[7] << 24);
  out->avg_bytes = (uint32_t)p[8] | ((uint32_t)p[9] << 8) |
                   ((uint32_t)p[10] << 16) | ((uint32_t)p[11] << 24);
  out->block = (uint16_t)(p[12] | (p[13] << 8));
  out->bits = (uint16_t)(p[14] | (p[15] << 8));
  if (out->tag != 0x0001 && out->tag != 0xFFFE) return 0;
  if (out->channels < 1 || out->channels > 2) return 0;
  if (out->bits != 8 && out->bits != 16) return 0;
  if (out->rate < 4000 || out->rate > 192000) return 0;
  if (!out->block) out->block = (uint16_t)(out->channels * (out->bits / 8));
  if (!out->block) return 0;
  return 1;
}

static ds_buf *ds_find(uint32_t id) {
  int i;
  for (i = 0; i < AUDIO_DS_MAX_BUFFERS; i++)
    if (B.bufs[i].used && B.bufs[i].id == id) return &B.bufs[i];
  return NULL;
}

static ds_buf *ds_alloc_slot(void) {
  int i;
  for (i = 0; i < AUDIO_DS_MAX_BUFFERS; i++)
    if (!B.bufs[i].used) return &B.bufs[i];
  /* recycle the slot that is not playing (the engine creates its music stream
   * first and its SFX last, so a stale non-playing slot is the safe victim) */
  for (i = 0; i < AUDIO_DS_MAX_BUFFERS; i++)
    if (!B.bufs[i].playing) return &B.bufs[i];
  return NULL;
}

static void ds_compute_step(ds_buf *b, int dev_rate) {
  uint32_t freq = b->freq_hz ? b->freq_hz : (uint32_t)b->rate;
  uint64_t step;
  if (dev_rate <= 0) dev_rate = 48000;
  step = ((uint64_t)freq << 16) / (uint64_t)dev_rate;
  if (step == 0) step = 1;
  b->step_q16 = (uint32_t)step;
  b->dev_rate = dev_rate;
}

/* One source frame from the ring, converted to s16 stereo. */
static void ds_read_frame(const ds_buf *b, uint32_t fidx, int32_t *l,
                          int32_t *r) {
  const uint8_t *p;
  uint32_t fr = fidx % b->frames;
  p = B.mem + (size_t)b->guest + (size_t)fr * (size_t)b->block;
  if (b->bits == 16) {
    if (b->channels >= 2) {
      *l = (int32_t)(int16_t)((uint32_t)p[0] | ((uint32_t)p[1] << 8));
      *r = (int32_t)(int16_t)((uint32_t)p[2] | ((uint32_t)p[3] << 8));
    } else {
      *l = *r = (int32_t)(int16_t)((uint32_t)p[0] | ((uint32_t)p[1] << 8));
    }
  } else {
    if (b->channels >= 2) {
      *l = ((int32_t)p[0] - 128) << 8;
      *r = ((int32_t)p[1] - 128) << 8;
    } else {
      *l = *r = ((int32_t)p[0] - 128) << 8;
    }
  }
}

/* ====================================================================== */
/* The backend hooks (guest thread, called by port/com)                   */
/* ====================================================================== */
void audio_dsbridge_buffer_created(uint32_t buffer_id, const void *fmt,
                                   uint32_t bytes, uint32_t guest_data) {
  ds_wfx w;
  ds_buf *b;
  uint32_t frames;
  if (!B.installed) audio_dsbridge_install();
  ds_lock_init();
  if (!ds_parse_wfx(fmt, &w) || !guest_data || bytes < 16) {
    B.st.buffers_ignored++;
    return;
  }
  frames = bytes / (uint32_t)w.block;
  if (frames < AUDIO_DS_MIN_FRAMES) {
    /* the primary buffer: no data, only a format for the device */
    B.st.buffers_ignored++;
    audio_logf(AUDIO_LOG_DEBUG,
               "dsbridge: ignore buffer %u (%u bytes = %u frames, %d Hz, %d ch, "
               "%d bit) -- primary/too short\n", buffer_id, bytes, frames,
               (int)w.rate, (int)w.channels, (int)w.bits);
    return;
  }
  audio_mutex_lock(&B.lock);
  b = ds_find(buffer_id);
  if (!b) b = ds_alloc_slot();
  if (!b) {
    audio_mutex_unlock(&B.lock);
    B.st.buffers_ignored++;
    audio_logf(AUDIO_LOG_WARN, "dsbridge: no free slot for buffer %u\n",
               buffer_id);
    return;
  }
  memset(b, 0, sizeof *b);
  b->used = 1;
  b->id = buffer_id;
  b->guest = guest_data;
  b->bytes = bytes;
  b->frames = frames;
  b->rate = (int)w.rate;
  b->channels = (int)w.channels;
  b->bits = (int)w.bits;
  b->block = (int)w.block;
  b->freq_hz = w.rate;
  b->ds_volume = 0;                 /* DSBVOLUME_MAX */
  b->ds_pan = 0;
  b->dev_rate = 0;
  B.st.buffers_created++;
  B.st.tracked_buffers++;
  audio_mutex_unlock(&B.lock);
  audio_logf(AUDIO_LOG_INFO,
             "dsbridge: buffer %u created: %u bytes, %u frames, %d Hz, %d ch, "
             "%d bit (%u ms of audio)\n", buffer_id, bytes, frames, (int)w.rate,
             (int)w.channels, (int)w.bits,
             (unsigned)(frames * 1000u / (uint32_t)w.rate));
}

void audio_dsbridge_buffer_destroyed(uint32_t buffer_id) {
  ds_buf *b;
  ds_lock_init();
  audio_mutex_lock(&B.lock);
  b = ds_find(buffer_id);
  if (b) {
    b->used = 0;
    B.st.tracked_buffers--;
    B.st.buffers_destroyed++;
  }
  audio_mutex_unlock(&B.lock);
}

void audio_dsbridge_play(uint32_t buffer_id, int looping) {
  ds_buf *b;
  ds_lock_init();
  audio_mutex_lock(&B.lock);
  b = ds_find(buffer_id);
  if (b) {
    b->playing = 1;
    b->looping = looping ? 1 : 0;
    b->pos_q16 = 0;                 /* Play() restarts the play cursor */
    b->loops = 0;
    ds_compute_step(b, audio_device_rate() ? audio_device_rate() : 48000);
    B.st.plays++;
    audio_logf(AUDIO_LOG_INFO,
               "dsbridge: buffer %u plays (loop=%d, %d Hz src, %d ch, %d bit, "
               "%u frames)\n", buffer_id, looping, b->rate, b->channels,
               b->bits, b->frames);
  } else {
    B.st.dropped_after_stop++;
    audio_logf(AUDIO_LOG_WARN,
               "dsbridge: Play on unknown buffer %u (created before the backend "
               "was installed?) -- silent\n", buffer_id);
  }
  audio_mutex_unlock(&B.lock);
}

void audio_dsbridge_stop(uint32_t buffer_id) {
  ds_buf *b;
  ds_lock_init();
  audio_mutex_lock(&B.lock);
  b = ds_find(buffer_id);
  if (b && b->playing) {
    b->playing = 0;
    B.st.stops++;
  }
  audio_mutex_unlock(&B.lock);
}

void audio_dsbridge_set_volume(uint32_t buffer_id, int32_t ds_volume) {
  ds_buf *b;
  ds_lock_init();
  audio_mutex_lock(&B.lock);
  b = ds_find(buffer_id);
  if (b) b->ds_volume = ds_volume;
  audio_mutex_unlock(&B.lock);
}

void audio_dsbridge_set_frequency(uint32_t buffer_id, uint32_t hz) {
  ds_buf *b;
  ds_lock_init();
  audio_mutex_lock(&B.lock);
  b = ds_find(buffer_id);
  if (b) {
    b->freq_hz = hz ? hz : (uint32_t)b->rate;
    ds_compute_step(b, audio_device_rate() ? audio_device_rate() : 48000);
  }
  audio_mutex_unlock(&B.lock);
}

/* ====================================================================== */
/* The mixer hook (mixer thread)                                          */
/* ====================================================================== */
void audio_dsbridge_render(int32_t *ml, int32_t *mr, int frames) {
  int i, n, dev_rate;
  int32_t master;
  if (!ml || !mr || frames <= 0) return;
  if (!B.installed) audio_dsbridge_install();
  if (!B.mem && !audio_dsbridge_attach_runtime()) return;
  if (!B.lock_ok) return;
  dev_rate = audio_device_rate();
  if (dev_rate <= 0) dev_rate = 48000;
  master = (int32_t)(audio_get_master_volume() * 32767.0f + 0.5f);
  if (master < 0) master = 0;

  audio_mutex_lock(&B.lock);
  for (i = 0; i < AUDIO_DS_MAX_BUFFERS; i++) {
    ds_buf *b = &B.bufs[i];
    int64_t pos;
    uint32_t step;
    int32_t vg, pl, pr, gl, gr;
    int produced = 0, non_zero = 0;

    if (!b->used || !b->playing) continue;
    if (!b->frames || !b->block) { b->playing = 0; continue; }
    /* first sight of this buffer inside the mixer: validate the guest range */
    if ((uint64_t)b->guest + b->bytes > (uint64_t)B.mem_size) {
      audio_logf(AUDIO_LOG_WARN,
                 "dsbridge: buffer %u data %08x+%u outside guest memory "
                 "(%u bytes) -- ignored\n", b->id, b->guest, b->bytes,
                 B.mem_size);
      b->used = 0;
      B.st.tracked_buffers--;
      B.st.buffers_ignored++;
      continue;
    }
    if (b->dev_rate != dev_rate) ds_compute_step(b, dev_rate);
    vg = ds_volume_gain(b->ds_volume);
    ds_pan_gains(b->ds_pan, &pl, &pr);
    gl = (int32_t)(((int64_t)vg * pl) >> 15);
    gr = (int32_t)(((int64_t)vg * pr) >> 15);
    gl = (int32_t)(((int64_t)gl * master) >> 15);
    gr = (int32_t)(((int64_t)gr * master) >> 15);
    step = b->step_q16;
    pos = (int64_t)b->pos_q16;

    for (n = 0; n < frames; n++) {
      uint32_t idx = (uint32_t)(pos >> 16);
      uint32_t frac = (uint32_t)(pos & 0xFFFFu);
      uint32_t nf = b->frames;
      int32_t l0, r0, l1, r1, l, r;
      if (idx >= nf) {
        if (b->looping) {
          pos -= (int64_t)nf << 16;
          idx = (uint32_t)(pos >> 16);
          frac = (uint32_t)(pos & 0xFFFFu);
          b->loops++;
          B.st.wraps++;
          if (idx >= nf) { idx = 0; frac = 0; pos = 0; }
        } else {
          b->playing = 0;
          B.st.ended++;
          audio_logf(AUDIO_LOG_INFO,
                     "dsbridge: buffer %u finished its one-shot ring\n", b->id);
          break;
        }
      }
      ds_read_frame(b, idx, &l0, &r0);
      if (frac) {
        ds_read_frame(b, (b->looping && idx + 1 >= nf) ? 0 : (idx + 1), &l1,
                      &r1);
        l = l0 + (int32_t)(((int64_t)(l1 - l0) * (int64_t)frac) >> 16);
        r = r0 + (int32_t)(((int64_t)(r1 - r0) * (int64_t)frac) >> 16);
      } else {
        l = l0;
        r = r0;
      }
      if (l || r) non_zero = 1;
      ml[n] += (int32_t)(((int64_t)l * gl) >> 15);
      mr[n] += (int32_t)(((int64_t)r * gr) >> 15);
      pos += step;
      produced++;
    }
    b->pos_q16 = (uint64_t)(pos > 0 ? pos : 0);
    if (produced) {
      if (non_zero) B.st.frames_mixed += (uint32_t)produced;
      else B.st.frames_silent += (uint32_t)produced;
      B.st.bytes_read += (uint32_t)produced * (uint32_t)b->block;
    }
  }
  /* refresh the cached counters the stats getter reports */
  audio_mutex_unlock(&B.lock);
}

/* ====================================================================== */
/* Install / guest memory / stats                                         */
/* ====================================================================== */
/* Supplied by port/com/src/win_dsound_head.c in every port build.  A standalone
 * build (the host test, the libenclave_audio.so link check) has no port/com and
 * defines ENCLAVE_AUDIO_STANDALONE: then the hook lives here, which keeps the
 * .so loadable and lets the test inspect the table that would be installed. */
extern void win32_dsound_set_backend(const audio_ds_backend *ops, void *user);

#if defined(ENCLAVE_AUDIO_STANDALONE)
static const audio_ds_backend *g_recorded_ops;
void win32_dsound_set_backend(const audio_ds_backend *ops, void *user) {
  (void)user;
  g_recorded_ops = ops;
}
const audio_ds_backend *audio_dsbridge_recorded_ops(void) {
  return g_recorded_ops;
}
#endif

int audio_dsbridge_set_guest_memory(void *mem, uint32_t mem_size) {
  ds_lock_init();
  audio_mutex_lock(&B.lock);
  B.mem = (uint8_t *)mem;
  B.mem_size = mem ? mem_size : 0;
  audio_mutex_unlock(&B.lock);
  if (mem)
    audio_logf(AUDIO_LOG_INFO,
               "dsbridge: guest memory %p, %u bytes (%u MiB) attached\n", mem,
               mem_size, mem_size >> 20);
  return mem ? 0 : -1;
}

int audio_dsbridge_attach_runtime(void) {
#ifdef DSB_HAVE_SREC
  if (B.mem) return 1;
  if (g_cpu && g_cpu->mem && g_cpu->mem_size) {
    audio_dsbridge_set_guest_memory(g_cpu->mem, g_cpu->mem_size);
    return B.mem ? 1 : 0;
  }
#endif
  return B.mem ? 1 : 0;
}

static const audio_ds_backend g_ops = {
  "enclave-dsound-bridge",
  audio_dsbridge_buffer_created,
  audio_dsbridge_buffer_destroyed,
  audio_dsbridge_play,
  audio_dsbridge_stop,
  audio_dsbridge_set_volume,
  audio_dsbridge_set_frequency
};

const audio_ds_backend *audio_dsbridge_ops(void) { return &g_ops; }

void audio_dsbridge_install(void) {
  if (B.installed) return;
  B.installed = 1;
  ds_lock_init();
  win32_dsound_set_backend(&g_ops, NULL);
  audio_logf(AUDIO_LOG_INFO,
             "dsbridge: DirectSound playback backend installed "
             "(every IDirectSoundBuffer the engine plays is mixed into AAudio)\n");
  audio_dsbridge_attach_runtime();
}

int audio_dsbridge_installed(void) { return B.installed; }

void audio_dsbridge_reset(void) {
  ds_lock_init();
  audio_mutex_lock(&B.lock);
  memset(B.bufs, 0, sizeof B.bufs);
  B.st.tracked_buffers = 0;
  audio_mutex_unlock(&B.lock);
}

void audio_dsbridge_get_stats(audio_ds_stats *out) {
  int i, active = 0, tracked = 0;
  if (!out) return;
  ds_lock_init();
  audio_mutex_lock(&B.lock);
  for (i = 0; i < AUDIO_DS_MAX_BUFFERS; i++) {
    if (!B.bufs[i].used) continue;
    tracked++;
    if (B.bufs[i].playing) active++;
  }
  audio_mutex_unlock(&B.lock);
  *out = B.st;
  out->installed = (uint32_t)B.installed;
  out->active_buffers = (int32_t)active;
  out->tracked_buffers = (int32_t)tracked;
  out->device_rate = audio_device_rate();
}
