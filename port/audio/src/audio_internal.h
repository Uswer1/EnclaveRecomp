/* audio_internal.h -- shared internals of the audio subsystem.
 *
 * Layering:
 *
 *   audio.h                public, engine-facing API
 *   audio_core.c           voice table, command ring, mixer, 3D, stats
 *   xwc_reader.c           .xwc container -> Ogg -> stb_vorbis -> PCM
 *   audio_android.c        AAudio device backend (host: a paced stub backend)
 *   audio_platform.c       threads / time / file I/O / logging / formatter
 *   win_winmm.c            Win32 waveOut emulation -> guest-PCM feed
 *   win_dsound.c           IDirectSound8 COM emulation
 *
 * Only audio_core.c and audio_android.c include this header.
 */
#ifndef ENCLAVE_AUDIO_INTERNAL_H
#define ENCLAVE_AUDIO_INTERNAL_H

#include "audio.h"
#include "audio_platform.h"
#include "xwc_reader.h"

/* ====================================================================== */
/* Lock-free single-producer / single-consumer frame ring                 */
/* ====================================================================== */
typedef struct audio_ring {
  int16_t *data;
  uint32_t cap;          /* frames, power of two                         */
  uint32_t mask;
  uint32_t channels;
  uint32_t w;            /* free-running producer frame counter          */
  uint32_t r;            /* free-running consumer frame counter          */
} audio_ring;

int      audio_ring_init(audio_ring *r, uint32_t frames, uint32_t channels);
void     audio_ring_free(audio_ring *r);
uint32_t audio_ring_space(const audio_ring *r);
uint32_t audio_ring_avail(const audio_ring *r);
uint32_t audio_ring_write(audio_ring *r, const int16_t *src, uint32_t frames);
uint32_t audio_ring_read(audio_ring *r, int16_t *dst, uint32_t frames);

/* ====================================================================== */
/* Device backend (audio_android.c)                                       */
/* ====================================================================== */
#define AUDIO_PERIOD_MS 10

int      audio_backend_open(int rate, int channels);
void     audio_backend_close(void);
int      audio_backend_ok(void);
int      audio_backend_rate(void);
int      audio_backend_channels(void);
/* Push interleaved device-format s16 frames.  Returns frames accepted. */
uint32_t audio_backend_write(const int16_t *pcm, uint32_t frames);
/* One mixer-period hook on the mixer thread: handles stream restart after an
 * AAudio error callback, and drains the device ring towards the hardware. */
void     audio_backend_tick(void);
void     audio_backend_pause(int paused);
uint32_t audio_backend_underruns(void);
uint32_t audio_backend_restarts(void);

/* ====================================================================== */
/* Mixer core (audio_core.c) -- used by the winmm shim                    */
/* ====================================================================== */
/* PCM block descriptor handed to the guest-PCM done callback. */
typedef struct audio_guest_pcm {
  int      open;
  int      paused;
  int      rate;
  int      channels;
  int      bits;
  uint32_t src_consumed;      /* frames taken out of the ring so far        */
  /* pending (tag, end-position) blocks, FIFO */
  void    *tag[64];
  uint32_t end[64];
  uint32_t head, tail;
  audio_guest_pcm_done_fn done_fn;
  void    *done_user;
  uint32_t dropped_frames;
} audio_guest_pcm;

/* Used by win_winmm.c to translate guest PCM into the device format.  All of
 * these are called from the guest thread except where noted. */
audio_guest_pcm *audio_core_guest_pcm(void);

#endif /* ENCLAVE_AUDIO_INTERNAL_H */
