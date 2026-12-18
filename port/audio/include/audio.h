/* audio.h -- engine-facing audio API for the Enclave (Starbreeze / MSystem)
 * static-recompilation port.
 *
 * This is the surface the *recompiled game* uses (in practice: the place where
 * MSystem.dll's CSoundSystem/CAudio layer is redirected to, and where the
 * binkw32 waveOut audio path lands).  It is deliberately small, 32-bit clean,
 * and never blocks the caller:
 *
 *   - audio_play()/audio_play_3d() only claim a voice slot and push a command
 *     into a lock-free ring; all file I/O and Vorbis decoding happens on the
 *     mixer thread.
 *   - audio_update() is the per-frame guest-thread hook; it is O(voices) and
 *     does no I/O, no allocation and no locking.
 *
 * Threading: every function except audio_update()/audio_stop()/audio_get_stats()
 * is safe to call from the guest thread only.  The ABI contract is "one guest
 * thread"; the mixer thread and the AAudio callback thread are internal.
 *
 * All sample ids come from audio_bank_open()/audio_sound_id(); a "sound id" is
 * a 32-bit value: (bank << 24) | sample_index.
 */
#ifndef ENCLAVE_AUDIO_H
#define ENCLAVE_AUDIO_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ---------------------------------------------------------------------- */
/* Limits                                                                  */
/* ---------------------------------------------------------------------- */
#define AUDIO_MAX_BANKS      8
#define AUDIO_MAX_VOICES     32
#define AUDIO_MAX_SAMPLES    (1 << 23)      /* per sound-id index field      */
#define AUDIO_MAX_NAME       64

/* Loop control for audio_play(). */
#define AUDIO_LOOP_OFF       0
#define AUDIO_LOOP_ON        1

/* Returned by every failing call. */
#define AUDIO_INVALID        (-1)

/* ---------------------------------------------------------------------- */
/* Device / engine lifecycle                                              */
/* ---------------------------------------------------------------------- */
/* Start the output device and the mixer thread.  `rate` and `channels` are the
 * requested device format (0 = pick sane defaults: 48000 Hz, 2 channels).
 * Returns 0 on success, -1 on failure (the engine keeps running silently).
 * Calling it twice is idempotent. */
int  audio_init(int rate, int channels);

/* Stop the mixer thread and the device, free every bank.  Safe when not
 * initialised. */
void audio_shutdown(void);

/* 1 once audio_init() succeeded. */
int  audio_is_initialised(void);

/* Offline (device-less) mode: sets the mixer up without opening an output
 * device and without starting the mixer thread; the caller then drives the
 * mixer with audio_render_offline().  Used by the tests and by WAV dumping.
 * audio_init() upgrades an offline engine to a real device if needed. */
int  audio_offline_start(int rate, int channels);
void audio_offline_stop(void);

/* The actual format in use (after any device negotiation). */
int  audio_device_rate(void);
int  audio_device_channels(void);

/* ---------------------------------------------------------------------- */
/* Banks (.xwc)                                                            */
/* ---------------------------------------------------------------------- */
/* Open an .xwc bank (path is a host path: on Android the app's
 * .../files/Sbz1/Waves_0.xwc, on the host test D:\...\Sbz1\Waves_0.xwc).
 * Returns a bank handle >= 0, or AUDIO_INVALID.  Only the container index and
 * the sample table are read here; sample payloads are read lazily by the
 * mixer thread. */
int         audio_bank_open(const char *path);

/* Close one bank and stop every voice that plays from it. */
void        audio_bank_close(int bank);

/* Number of open banks. */
int         audio_bank_count(void);

/* Samples in one bank (0 if the handle is invalid). */
int         audio_bank_samples(int bank);

/* Name of a sample, "" when unavailable. */
const char *audio_bank_sample_name(int bank, int index);

/* Path the bank was opened from (diagnostics). */
const char *audio_bank_path(int bank);

/* Compose / decompose a sound id. */
int         audio_sound_id(int bank, int index);
int         audio_sound_bank(int sound_id);
int         audio_sound_index(int sound_id);

/* Per-sample metadata; 0 / AUDIO_INVALID when unknown.
 * rate/channels are parsed from the Vorbis identification header. */
int         audio_sound_rate(int sound_id);
int         audio_sound_channels(int sound_id);
int         audio_sound_frames(int sound_id);       /* 0 = unknown */
float       audio_sound_seconds(int sound_id);

/* Linear search for a sample name across all open banks (or only `bank` when
 * bank >= 0).  Returns a sound id or AUDIO_INVALID. */
int         audio_sound_find(int bank, const char *name);

/* ---------------------------------------------------------------------- */
/* Playback                                                                */
/* ---------------------------------------------------------------------- */
/* Start a sound.  volume is 0..1 (clamped, linear), pan is -1 (left) .. +1
 * (right), 0 = centre.  Returns a voice handle >= 0, or AUDIO_INVALID if no
 * voice slot or command slot was free (never blocks, never decodes). */
int  audio_play(int sound_id, float volume, float pan, int loop);

/* Positioned variant.  The sound is attenuated and panned according to the
 * listener set with audio_listener_set() (DirectSound3D-style, SND_USE3D=1). */
int  audio_play_3d(int sound_id, float x, float y, float z, float volume,
                   int loop);

/* Stop one voice (asynchronous: the slot is reclaimed within one mixer
 * period).  Ignored for stale handles. */
void audio_stop(int voice);

/* Stop every voice (fade-less). */
void audio_stop_all(void);

/* 1 while the voice handle is still valid and playing. */
int  audio_voice_active(int voice);

/* Playback position of a voice in 0..1 (0 when unknown). */
float audio_voice_position(int voice);

/* Master volume, 0..1 (applied on top of per-voice volume). */
void  audio_set_master_volume(float v);
float audio_get_master_volume(void);

/* Per-frame guest-thread hook: reclaims finished voices, refreshes stats.
 * Never blocks. */
void audio_update(void);

/* ---------------------------------------------------------------------- */
/* Listener (3D)                                                           */
/* ---------------------------------------------------------------------- */
typedef struct audio_listener {
  float px, py, pz;          /* position                                    */
  float fx, fy, fz;          /* forward (unit-ish)                          */
  float ux, uy, uz;          /* up (unit-ish)                               */
  float min_distance;        /* no attenuation inside this radius           */
  float max_distance;        /* distances beyond are clamped                */
  float rolloff;             /* 0 = no distance attenuation, 1 = physical   */
} audio_listener;

/* Fill in the engine defaults (origin, looking down -Z, up +Y, min 1, max 100,
 * rolloff 1). */
void audio_listener_default(audio_listener *l);

/* Install the listener used by subsequent audio_play_3d() voices.  Cheap: the
 * 3D maths is done on the mixer thread. */
void audio_listener_set(const audio_listener *l);

/* Convenience: position + forward only (up derived as world +Y). */
void audio_listener_set_simple(float px, float py, float pz,
                               float fx, float fy, float fz);

/* Read back the current listener. */
void audio_listener_get(audio_listener *out);

/* ---------------------------------------------------------------------- */
/* App lifecycle (Android: call from the Activity/GameActivity callbacks)   */
/* ---------------------------------------------------------------------- */
/* Pause: the device stream is paused and the ring drains into silence.      */
void audio_pause(void);
/* Resume after audio_pause().  The backend restarts the stream if it was
 * invalidated while paused. */
void audio_resume(void);
/* 1 while paused. */
int  audio_paused(void);

/* ---------------------------------------------------------------------- */
/* Diagnostics                                                            */
/* ---------------------------------------------------------------------- */
typedef struct audio_stats {
  uint32_t frames_rendered;    /* frames produced by the mixer             */
  uint32_t voices_started;     /* successful stream opens                  */
  uint32_t voices_failed;      /* sounds that could not be decoded         */
  uint32_t voices_finished;    /* voices that ran to completion            */
  uint32_t commands_dropped;   /* audio_play() calls lost (ring full)      */
  uint32_t decode_dropped;     /* frames dropped because the ring was full */
  uint32_t underruns;          /* backend starved (device-side)            */
  uint32_t stream_restarts;    /* AAudio stream rebuilds                   */
  uint32_t guest_pcm_frames;   /* PCM frames accepted from the winmm shim  */
  uint32_t guest_pcm_dropped;  /* PCM frames refused (ring full)           */
  int32_t  active_voices;
  int32_t  pending_commands;
  int32_t  backend_ok;
  int32_t  backend_rate;
  int32_t  backend_channels;
} audio_stats;

void audio_get_stats(audio_stats *out);

/* ---------------------------------------------------------------------- */
/* Guest-PCM feed (waveOut emulation)                                      */
/*                                                                          */
/* The binkw32 module is the only guest module that imports waveOut*; it     */
/* hands us fully mixed PCM buffers.  Those are queued here and summed into    */
/* the same output stream as the decoded Vorbis voices, rate-converted and    */
/* format-converted on the mixer thread.                                    */
/* ---------------------------------------------------------------------- */

/* Called from waveOutOpen().  `bits` is 8 or 16, channels 1 or 2.  Returns 0
 * on success. */
int  audio_guest_pcm_open(int rate, int channels, int bits);

/* Called from waveOutClose()/waveOutReset(). */
void audio_guest_pcm_close(void);

/* Non-blocking submit of `frames` interleaved frames.  Returns the number of
 * frames accepted (may be less than requested, 0 when the ring is full).
 * `tag` is opaque to the audio core and handed back through the done callback
 * once the mixer has consumed the frames. */
int  audio_guest_pcm_queue(const void *pcm, int frames, void *tag);

/* Drop queued PCM (waveOutReset). */
void audio_guest_pcm_flush(void);

/* Pause/resume the guest-PCM path only (waveOutPause/waveOutRestart). */
void audio_guest_pcm_pause(int paused);

/* Called on the mixer thread when every frame of a queued block has been
 * consumed.  Register once, from the guest thread, before the first queue. */
typedef void (*audio_guest_pcm_done_fn)(void *tag, void *user);
void audio_guest_pcm_set_done_callback(audio_guest_pcm_done_fn fn, void *user);

/* Format currently accepted from the guest (0 when closed). */
int  audio_guest_pcm_rate(void);
int  audio_guest_pcm_channels(void);

/* Free frames currently available in the guest-PCM ring (0 when closed).
 * Lets a producer that cannot rewind its source (the Bink movie audio feed)
 * read exactly as much PCM as the ring can take. */
int  audio_guest_pcm_free_frames(void);

/* ---------------------------------------------------------------------- */
/* Render hook (host tests / offline dumping)                              */
/*                                                                          */
/* Mixes `frames` interleaved device-format frames into `dst` without        */
/* touching the device.  Used by test_audio.c to prove the mixer path is     */
/* bit-exact and deterministic; also usable to dump gameplay audio to a WAV. */
/* Returns the number of frames written.                                    */
/* ---------------------------------------------------------------------- */
int  audio_render_offline(int16_t *dst, int frames);

#ifdef __cplusplus
}
#endif

#endif /* ENCLAVE_AUDIO_H */
