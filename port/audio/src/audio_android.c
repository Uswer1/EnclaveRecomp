/* audio_android.c -- output backend.
 *
 * Android: a single AAudio output stream (API 26+, i.e. Android 8+; the port
 * targets Android 12), int16, shared mode, low latency, opened at the mixer's
 * rate/channels.  AAudio's data callback is the only consumer of the backend
 * ring: it copies frames out and zero-fills on starvation.  The AAudio error
 * callback never calls back into AAudio (that is explicitly not allowed); it
 * only raises a flag that the mixer thread turns into a stream rebuild in
 * audio_backend_tick().  Nothing here needs JNI: the app only has to call
 * audio_pause()/audio_resume() from its Activity lifecycle callbacks.
 *
 * Windows host build: the same interface with a paced "null device" thread so
 * the mixer, the rings and the thread hand-off are exercised by the host test
 * without any audio hardware.
 */
#include "audio_internal.h"

#define RING_FRAMES 16384

#if defined(__ANDROID__)

/* ====================================================================== */
/* AAudio backend                                                         */
/* ====================================================================== */
#include <aaudio/AAudio.h>

static struct {
  AAudioStream *stream;
  audio_ring    ring;
  int           rate;
  int           channels;
  int           ok;
  int           paused;
  volatile int  restart_request;
  volatile int  last_error;
  uint32_t      underruns;
  uint32_t      restarts;
  int           ring_ready;
} B;

static aaudio_data_callback_result_t data_cb(AAudioStream *stream, void *user,
                                             void *audio_data,
                                             int32_t num_frames) {
  int16_t *dst = (int16_t *)audio_data;
  uint32_t ch = (uint32_t)B.channels;
  uint32_t got = 0;
  (void)stream;
  (void)user;
  if (B.ring_ready && num_frames > 0)
    got = audio_ring_read(&B.ring, dst, (uint32_t)num_frames);
  if (got < (uint32_t)num_frames) {
    memset(dst + (size_t)got * ch, 0,
           (size_t)((uint32_t)num_frames - got) * ch * sizeof(int16_t));
    B.underruns++;
  }
  return AAUDIO_CALLBACK_RESULT_CONTINUE;
}

static void error_cb(AAudioStream *stream, void *user, aaudio_result_t error) {
  (void)stream;
  (void)user;
  B.last_error = (int)error;
  B.restart_request = 1;
}

static void backend_teardown(void) {
  if (B.stream) {
    AAudioStream_requestStop(B.stream);
    AAudioStream_close(B.stream);
    B.stream = NULL;
  }
  if (B.ring_ready) {
    audio_ring_free(&B.ring);
    B.ring_ready = 0;
  }
  B.ok = 0;
}

static int backend_open_once(int rate, int channels) {
  AAudioStreamBuilder *builder = NULL;
  aaudio_result_t rc;
  int period = rate * AUDIO_PERIOD_MS / 1000;

  rc = AAudio_createStreamBuilder(&builder);
  if (rc != AAUDIO_OK || !builder) {
    audio_logf(AUDIO_LOG_ERROR, "aaudio: createStreamBuilder failed (%d)\n",
               (int)rc);
    return -1;
  }
  AAudioStreamBuilder_setDirection(builder, AAUDIO_DIRECTION_OUTPUT);
  AAudioStreamBuilder_setSharingMode(builder, AAUDIO_SHARING_MODE_SHARED);
  AAudioStreamBuilder_setFormat(builder, AAUDIO_FORMAT_PCM_I16);
  AAudioStreamBuilder_setChannelCount(builder, channels);
  AAudioStreamBuilder_setSampleRate(builder, rate);
  AAudioStreamBuilder_setPerformanceMode(builder,
                                         AAUDIO_PERFORMANCE_MODE_LOW_LATENCY);
  AAudioStreamBuilder_setDataCallback(builder, data_cb, NULL);
  AAudioStreamBuilder_setErrorCallback(builder, error_cb, NULL);
  AAudioStreamBuilder_setBufferCapacityInFrames(builder, period * 4);

  rc = AAudioStreamBuilder_openStream(builder, &B.stream);
  AAudioStreamBuilder_delete(builder);
  if (rc != AAUDIO_OK || !B.stream) {
    audio_logf(AUDIO_LOG_ERROR, "aaudio: openStream failed (%d)\n", (int)rc);
    B.stream = NULL;
    return -1;
  }

  B.rate = AAudioStream_getSampleRate(B.stream);
  B.channels = AAudioStream_getChannelCount(B.stream);
  if (B.rate <= 0) B.rate = rate;
  if (B.channels != 1 && B.channels != 2) B.channels = channels;
  if (audio_ring_init(&B.ring, RING_FRAMES, (uint32_t)B.channels) != 0) {
    audio_logf(AUDIO_LOG_ERROR, "aaudio: cannot allocate the ring\n");
    backend_teardown();
    return -1;
  }
  B.ring_ready = 1;
  B.restart_request = 0;
  rc = AAudioStream_requestStart(B.stream);
  if (rc != AAUDIO_OK) {
    audio_logf(AUDIO_LOG_ERROR, "aaudio: requestStart failed (%d)\n", (int)rc);
    backend_teardown();
    return -1;
  }
  B.ok = 1;
  B.paused = 0;
  audio_logf(AUDIO_LOG_INFO,
             "aaudio: stream %d Hz, %d ch, buffer %d frames, capacity %d\n",
             B.rate, B.channels,
             (int)AAudioStream_getBufferSizeInFrames(B.stream),
             (int)AAudioStream_getBufferCapacityInFrames(B.stream));
  return 0;
}

int audio_backend_open(int rate, int channels) {
  if (B.ring_ready) backend_teardown();
  if (backend_open_once(rate, channels) != 0) {
    /* the device may refuse the exact rate: retry at 48 kHz stereo */
    if (rate != 48000 || channels != 2) {
      audio_logf(AUDIO_LOG_WARN, "aaudio: retrying at 48000 Hz stereo\n");
      if (backend_open_once(48000, 2) == 0) return 0;
    }
    return -1;
  }
  return 0;
}

void audio_backend_close(void) { backend_teardown(); }

int audio_backend_ok(void) { return B.ok; }
int audio_backend_rate(void) { return B.rate; }
int audio_backend_channels(void) { return B.channels; }

uint32_t audio_backend_write(const int16_t *pcm, uint32_t frames) {
  if (!B.ok || !B.ring_ready) return 0;
  return audio_ring_write(&B.ring, pcm, frames);
}

void audio_backend_tick(void) {
  if (!B.restart_request) return;
  B.restart_request = 0;
  if (!B.ok) return;
  audio_logf(AUDIO_LOG_WARN,
             "aaudio: stream error %d, rebuilding the output stream\n",
             B.last_error);
  {
    int rate = B.rate, channels = B.channels;
    backend_teardown();
    if (backend_open_once(rate, channels) != 0 &&
        backend_open_once(48000, 2) != 0) {
      audio_logf(AUDIO_LOG_ERROR, "aaudio: rebuild failed; audio is silent\n");
      return;
    }
    B.restarts++;
  }
}

void audio_backend_pause(int paused) {
  if (!B.ok || !B.stream) return;
  if (paused == B.paused) return;
  if (paused) {
    AAudioStream_requestPause(B.stream);
    B.paused = 1;
  } else {
    AAudioStream_requestStart(B.stream);
    B.paused = 0;
  }
}

uint32_t audio_backend_underruns(void) {
  uint32_t x = B.underruns;
  if (B.ok && B.stream) {
    int32_t xruns = AAudioStream_getXRunCount(B.stream);
    if (xruns > 0) x += (uint32_t)xruns;
  }
  return x;
}

uint32_t audio_backend_restarts(void) { return B.restarts; }

#else   /* ================================================================ */
/* Windows host backend: a paced null device                              */
/* ====================================================================== */
/* The host test needs the real thread hand-off (mixer thread -> ring ->
 * consumer thread) without audio hardware, so this backend runs a consumer
 * thread that drains the ring at real-time pace and discards the frames. */

static struct {
  audio_ring   ring;
  audio_thread thread;
  int          rate;
  int          channels;
  int          ok;
  int          running;
  int          paused;
  uint32_t     underruns;
  uint32_t     restarts;
  int16_t     *scratch;
  void        *dump;          /* SREC_AUDIO_DUMP: raw s16le of the mixed output */
} B;

/* Diagnostic (host only): SREC_AUDIO_DUMP=<path> writes the exact mixed PCM
 * the mixer hands to the device backend (what AAudio receives on Android), as
 * raw interleaved s16le at B.rate / B.channels.  Off unless the variable is
 * set; used to verify the streamed music end to end without a speaker. */
static void *host_dump_open(const char *path) {
  void *h;
  if (!path || !path[0]) return 0;
  h = CreateFileA(path, 0x40000000u /* GENERIC_WRITE */, 0x1u /* SHARE_READ */,
                  0, 2u /* CREATE_ALWAYS */, 0x80u /* NORMAL */, 0);
  if (h == AP_INVALID_HANDLE || h == 0) {
    audio_logf(AUDIO_LOG_WARN, "host backend: cannot open dump '%s'\n", path);
    return 0;
  }
  audio_logf(AUDIO_LOG_INFO, "host backend: dumping mixed PCM to %s\n", path);
  return h;
}

static void host_consumer(void *arg) {
  uint32_t period_frames;
  uint64_t next;
  (void)arg;
  period_frames = (uint32_t)(B.rate * AUDIO_PERIOD_MS / 1000);
  if (period_frames < 64) period_frames = 64;
  next = audio_time_us();
  while (A_LOAD_RLX(&B.running)) {
    uint32_t got;
    if (A_LOAD_RLX(&B.paused)) {
      audio_sleep_ms(5);
      next = audio_time_us();
      continue;
    }
    got = audio_ring_read(&B.ring, B.scratch, period_frames);
    if (got < period_frames) B.underruns++;
    if (B.dump && got) {
      unsigned written = 0;
      WriteFile(B.dump, B.scratch, got * (uint32_t)B.channels * 2u, &written, 0);
    }
    next += (uint64_t)AUDIO_PERIOD_MS * 1000ull;
    {
      uint64_t now = audio_time_us();
      if (next > now) audio_sleep_ms((unsigned)((next - now) / 1000));
      else next = now;
    }
  }
}

int audio_backend_open(int rate, int channels) {
  if (B.ok) audio_backend_close();
  memset(&B, 0, sizeof B);
  B.rate = rate > 0 ? rate : 48000;
  B.channels = channels > 0 ? channels : 2;
  if (audio_ring_init(&B.ring, RING_FRAMES, (uint32_t)B.channels) != 0)
    return -1;
  B.scratch = (int16_t *)calloc((size_t)B.rate / 50 * B.channels + 64,
                                sizeof(int16_t));
  if (!B.scratch) {
    audio_ring_free(&B.ring);
    return -1;
  }
  B.ok = 1;
  A_STORE_RLX(&B.paused, 0);
  A_STORE_RLX(&B.running, 1);
  {
    char dump_path[512];
    unsigned long n = GetEnvironmentVariableA("SREC_AUDIO_DUMP", dump_path,
                                              (unsigned long)sizeof dump_path);
    if (n > 0 && n < (unsigned long)sizeof dump_path) B.dump = host_dump_open(dump_path);
  }
  if (audio_thread_start(&B.thread, host_consumer, NULL, "enclave-dev") != 0) {
    audio_logf(AUDIO_LOG_ERROR, "host backend: no consumer thread\n");
    B.ok = 0;
    return -1;
  }
  audio_logf(AUDIO_LOG_INFO,
             "host backend: paced null device at %d Hz, %d ch\n", B.rate,
             B.channels);
  return 0;
}

void audio_backend_close(void) {
  if (!B.ok && !B.ring.cap) return;
  A_STORE_RLX(&B.running, 0);
  audio_thread_join(&B.thread);
  if (B.dump) {
    CloseHandle(B.dump);
    B.dump = 0;
  }
  audio_ring_free(&B.ring);
  free(B.scratch);
  B.scratch = NULL;
  B.ok = 0;
}

int audio_backend_ok(void) { return B.ok; }
int audio_backend_rate(void) { return B.rate; }
int audio_backend_channels(void) { return B.channels; }

uint32_t audio_backend_write(const int16_t *pcm, uint32_t frames) {
  if (!B.ok) return 0;
  return audio_ring_write(&B.ring, pcm, frames);
}

void audio_backend_tick(void) {}
void audio_backend_pause(int paused) { A_STORE_RLX(&B.paused, paused ? 1 : 0); }
uint32_t audio_backend_underruns(void) { return B.underruns; }
uint32_t audio_backend_restarts(void) { return B.restarts; }

#endif
