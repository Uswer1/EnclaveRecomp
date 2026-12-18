/* audio_dsbridge.h -- bridge from the engine's DirectSound buffers to the
 * port's mixer (port/audio).
 *
 * WHY THIS EXISTS
 * ---------------
 * MSystem.dll's CSoundSystem mixes its audio with a 2002-era software mixer and
 * hands the result to the OS through IDirectSoundBuffer::Lock/Unlock (write)
 * and Play().  port/com already owns those COM objects and keeps every buffer's
 * sample memory *inside guest memory*, so the engine's Lock/Unlock work for
 * real.  What was missing was a device: nothing consumed those buffers.
 *
 * This bridge is that device.  It is registered with port/com through
 * win32_dsound_set_backend(); the shim then reports every buffer creation,
 * Play/Stop, SetVolume and SetFrequency, and the port's mixer thread renders
 * each playing buffer into the same output stream as the decoded .xwc voices
 * and the waveOut (Bink) PCM.
 *
 * THREADING
 *   The status callbacks (buffer_created/destroyed/play/stop/set_volume/
 *   set_frequency) run on the guest thread inside the COM methods.
 *   audio_dsbridge_render() runs on the mixer thread (and on the guest thread
 *   in offline/WAV mode).  A mutex protects the buffer table; it is held only
 *   for the duration of one 10 ms render pass.
 *
 * NOTHING BLOCKS THE GUEST: the callbacks only copy a handful of scalars.
 *
 * GUEST MEMORY
 *   Buffer data addresses are guest addresses.  The port's guest memory is
 *   identity-mapped (cpu->mem + guest_address), so the bridge needs (mem,
 *   mem_size) once.  In port builds it finds them through the runtime's g_cpu
 *   on first use (audio_dsbridge_attach_runtime()); the host test calls
 *   audio_dsbridge_set_guest_memory() explicitly.
 */
#ifndef ENCLAVE_AUDIO_DSBRIDGE_H
#define ENCLAVE_AUDIO_DSBRIDGE_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* How many engine DirectSound buffers are tracked at once.  CSoundSystem in
 * this build uses one buffer per sound voice plus a music stream; 32 is well
 * above what the engine creates and costs 32 * 64 bytes. */
#define AUDIO_DS_MAX_BUFFERS 32

/* Buffers shorter than this are not played: the primary buffer (DSCAPS
 * PRIMARYBUFFER, dwBufferBytes == 0) is reported by port/com with a 64-byte
 * placeholder, and anything under a couple of milliseconds is not audio. */
#define AUDIO_DS_MIN_FRAMES 32

/* The backend hook, ABI-identical to win32_dsound_backend in
 * port/com/include/com_guest.h.  It is duplicated here so port/audio stays
 * buildable without the guest-COM headers (host tests, the standalone .so). */
typedef struct audio_ds_backend {
  const char *name;
  void (*buffer_created)(uint32_t buffer_id, const void *fmt, uint32_t bytes,
                         uint32_t guest_data);
  void (*buffer_destroyed)(uint32_t buffer_id);
  void (*play)(uint32_t buffer_id, int looping);
  void (*stop)(uint32_t buffer_id);
  void (*set_volume)(uint32_t buffer_id, int32_t ds_volume);
  void (*set_frequency)(uint32_t buffer_id, uint32_t hz);
} audio_ds_backend;

/* Install the hook into port/com (idempotent, never fails, never blocks).
 * Call it before the engine creates its first DirectSound buffer; the audio
 * layer calls it from every early entry point it has (winmm timeGetTime /
 * mciSendStringA / waveOutOpen, audio_init, audio_guest_pcm_open) and the JNI
 * layer calls it from JNI_OnLoad.  Buffers created before the install are not
 * reported (port/com has no enumeration call), which is the one ordering the
 * caller must respect. */
void audio_dsbridge_install(void);

/* 1 once the hook is installed. */
int audio_dsbridge_installed(void);

/* The backend table itself (what port/com stores).  Exported so the host test
 * can drive the exact struct the shim calls, including the field order. */
const audio_ds_backend *audio_dsbridge_ops(void);

/* Register the guest address space (identity map: guest address A is at
 * mem + A, valid for A + n <= mem_size).  Returns 0 on success.  Also accepts
 * mem == NULL to detach. */
int audio_dsbridge_set_guest_memory(void *mem, uint32_t mem_size);

/* Port builds only: if no guest memory is registered yet, take it from the
 * recompiler runtime's global cpu (g_cpu).  Returns 1 when memory is known. */
int audio_dsbridge_attach_runtime(void);

/* Mixer hook: add every playing engine buffer into `ml`/`mr` (int32 stereo
 * accumulators, `frames` long, already 0-filled by the caller).  Called from
 * the mixer thread with the device's period.  Safe (and cheap) when nothing
 * plays. */
void audio_dsbridge_render(int32_t *ml, int32_t *mr, int frames);

/* Drop every tracked buffer (audio_shutdown / device change). */
void audio_dsbridge_reset(void);

/* ---- status hooks, called by the port/com shim ------------------------ */
/* `fmt` is a WAVEFORMATEX (18 bytes).  `guest_data` is the buffer's data area
 * in guest memory, `bytes` its size. */
void audio_dsbridge_buffer_created(uint32_t buffer_id, const void *fmt,
                                   uint32_t bytes, uint32_t guest_data);
void audio_dsbridge_buffer_destroyed(uint32_t buffer_id);
void audio_dsbridge_play(uint32_t buffer_id, int looping);
void audio_dsbridge_stop(uint32_t buffer_id);
void audio_dsbridge_set_volume(uint32_t buffer_id, int32_t ds_volume);
void audio_dsbridge_set_frequency(uint32_t buffer_id, uint32_t hz);

typedef struct audio_ds_stats {
  uint32_t installed;
  uint32_t buffers_created;
  uint32_t buffers_destroyed;
  uint32_t buffers_ignored;    /* too small / no data / bad format         */
  uint32_t plays;
  uint32_t stops;
  uint32_t frames_mixed;       /* output frames that carried engine audio  */
  uint32_t frames_silent;      /* output frames read from zeroed buffers   */
  uint32_t wraps;              /* times a looping buffer wrapped           */
  uint32_t ended;              /* non-looping buffers that ran out         */
  uint32_t bytes_read;
  int32_t  active_buffers;     /* buffers currently playing                */
  int32_t  tracked_buffers;
  int32_t  device_rate;
  int32_t  dropped_after_stop; /* render attempts on an unknown buffer id  */
} audio_ds_stats;

void audio_dsbridge_get_stats(audio_ds_stats *out);

#ifdef __cplusplus
}
#endif

#endif /* ENCLAVE_AUDIO_DSBRIDGE_H */
