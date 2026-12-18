/* win_winmm.c -- winmm.dll emulation for the Enclave port.
 *
 * What the game actually imports (port/win32/imports.json):
 *
 *   binkw32.dll  -> waveOutPrepareHeader, waveOutOpen, waveOutUnprepareHeader,
 *                   waveOutSetVolume, waveOutReset, waveOutRestart,
 *                   waveOutPause, waveOutWrite, waveOutClose, timeGetTime
 *   MSystem.dll  -> mciSendStringA
 *
 * binkw32 is the Bink video player's audio output: it hands us fully mixed PCM
 * buffers through waveOutWrite().  We copy each buffer into the engine's
 * guest-PCM ring (audio.h: audio_guest_pcm_*) and report WHDR_DONE when the
 * mixer has actually consumed those frames -- i.e. this behaves like a real
 * waveOut device, including pause/restart/reset, instead of dropping the audio
 * on the floor.
 *
 * The task description also lists waveOutGetNumDevs/waveOutGetDevCapsA,
 * timeBeginPeriod/timeEndPeriod; they are not imported by this build of the
 * game but are implemented here so that any future caller (or a Bink variant)
 * finds a sane answer.
 *
 * Guest structures are read/written through win32_internal.h's g_ld32/g_st32,
 * and every entry point follows the stdcall contract documented in win32.h:
 * read arguments with WA(), pop them with WRET/WEND.
 *
 * THREAD NOTE: the WAVEHDR "done" flag is written by the mixer thread through
 * the guest memory pointer, exactly like a real sound card's DMA completion
 * does from an ISR.  The guest must already tolerate that (it is the documented
 * waveOut contract: only touch the buffer after WHDR_DONE).  All other guest
 * memory access happens on the guest thread.
 */
#include "win32_internal.h"

#include "audio.h"
#include "audio_platform.h"
#include "audio_dsbridge.h"

/* ---------------------------------------------------------------------- */
/* Constants we need (win32.h deliberately stays audio-free)               */
/* ---------------------------------------------------------------------- */
#define WO_MMSYSERR_NOERROR       0
#define WO_MMSYSERR_ERROR         1
#define WO_MMSYSERR_BADDEVICEID   2
#define WO_MMSYSERR_ALLOCATED     4
#define WO_MMSYSERR_INVALHANDLE   5
#define WO_MMSYSERR_NODRIVER      6
#define WO_MMSYSERR_NOTSUPPORTED  8
#define WO_MMSYSERR_INVALPARAM    11

#define WO_WAVERR_BADFORMAT       32
#define WO_WAVERR_STILLPLAYING    33
#define WO_WAVERR_UNPREPARED      34

#define WAVE_FORMAT_PCM           0x0001
#define WAVE_FORMAT_EXTENSIBLE    0xFFFE
#define WAVE_MAPPER               0xFFFFFFFFu

#define CALLBACK_TYPEMASK         0x00070000u
#define CALLBACK_NULL             0x00000000u
#define CALLBACK_FUNCTION         0x00030000u

/* WAVEHDR (32-bit guest layout) */
#define WHDR_LPDATA       0
#define WHDR_BUFLEN       4
#define WHDR_BYTESREC     8
#define WHDR_USER         12
#define WHDR_FLAGS        16
#define WHDR_LOOPS        20
#define WHDR_NEXT         24
#define WHDR_RESERVED     28
#define WHDR_SIZE         32

#define WHDR_DONE         0x00000001u
#define WHDR_PREPARED     0x00000002u
#define WHDR_BEGINLOOP    0x00000004u
#define WHDR_ENDLOOP      0x00000008u
#define WHDR_INQUEUE      0x00000010u

#define WO_HANDLE         0x574F0001u     /* pseudo HWAVEOUT ("WO")  */

static struct {
  int      open;
  int      rate;
  int      channels;
  int      bits;
  int      paused;
  uint32_t volume;
  uint32_t opens;
  uint32_t writes;
  uint32_t frames_queued;
  uint32_t frames_dropped;
  uint32_t done_events;
  uint32_t t0_ms;
  int      t0_valid;
  int      logged_ds_hint;
} W;

/* ---------------------------------------------------------------------- */
/* WAVEHDR flag helpers                                                   */
/* ---------------------------------------------------------------------- */
static uint32_t hdr_flags(cpu_t *cpu, uint32_t hdr) {
  return g_ld32(cpu, hdr + WHDR_FLAGS);
}
static void hdr_set_done(cpu_t *cpu, uint32_t hdr) {
  uint32_t f = g_ld32(cpu, hdr + WHDR_FLAGS);
  f = (f | WHDR_DONE) & ~WHDR_INQUEUE;
  g_st32(cpu, hdr + WHDR_FLAGS, f);
}

/* Called from the mixer thread once every frame of a submitted block has been
 * consumed by the device.  `tag` is the guest address of the WAVEHDR. */
static void wo_block_done(void *tag, void *user) {
  cpu_t *cpu = win32_cpu;
  uint32_t hdr = (uint32_t)(uintptr_t)tag;
  (void)user;
  if (!cpu || !hdr) return;
  if (!g_range(cpu, hdr, WHDR_SIZE)) return;
  hdr_set_done(cpu, hdr);
  W.done_events++;
}

/* ---------------------------------------------------------------------- */
/* Helpers                                                                */
/* ---------------------------------------------------------------------- */
static int wo_parse_format(cpu_t *cpu, uint32_t wfx, int *rate_out,
                           int *ch_out, int *bits_out) {
  uint32_t tag, channels, rate, bits;
  if (!wfx || !g_range(cpu, wfx, 18)) return 0;
  tag = g_ld16(cpu, wfx + 0);
  channels = g_ld16(cpu, wfx + 2);
  rate = g_ld32(cpu, wfx + 4);
  bits = g_ld16(cpu, wfx + 14);
  if (channels < 1 || channels > 2) return 0;
  if (bits != 8 && bits != 16) return 0;
  if (rate < 4000 || rate > 192000) return 0;
  if (tag != WAVE_FORMAT_PCM && tag != WAVE_FORMAT_EXTENSIBLE) return 0;
  *rate_out = (int)rate;
  *ch_out = (int)channels;
  *bits_out = (int)bits;
  return 1;
}

static uint32_t wo_now_ms(void) {
  if (!W.t0_valid) {
    W.t0_ms = (uint32_t)audio_time_ms();
    W.t0_valid = 1;
  }
  return (uint32_t)audio_time_ms() - W.t0_ms;
}

/* ---------------------------------------------------------------------- */
/* waveOut                                                                */
/* ---------------------------------------------------------------------- */
void win_winmm_waveOutOpen(cpu_t *cpu) {
  WIN_BEGIN(cpu);
  uint32_t phwo = WA(cpu, 0);
  uint32_t device = WA(cpu, 1);
  uint32_t pwfx = WA(cpu, 2);
  uint32_t callback = WA(cpu, 3);
  uint32_t instance = WA(cpu, 4);
  uint32_t flags = WA(cpu, 5);
  int rate = 0, ch = 0, bits = 0;

  (void)instance;
  audio_dsbridge_install();
  if (W.open) {
    WRET(cpu, 6, (uint32_t)WO_MMSYSERR_ALLOCATED);
    return;
  }
  if (device != WAVE_MAPPER && device != 0) {
    win32_trace("winmm", "waveOutOpen", "bad device id %u\n", device);
    WRET(cpu, 6, (uint32_t)WO_MMSYSERR_BADDEVICEID);
    return;
  }
  if (!wo_parse_format(cpu, pwfx, &rate, &ch, &bits)) {
    win32_trace("winmm", "waveOutOpen", "unsupported format at %x\n", pwfx);
    WRET(cpu, 6, (uint32_t)WO_WAVERR_BADFORMAT);
    return;
  }
  if (audio_guest_pcm_open(rate, ch, bits) != 0) {
    win32_logf("winmm: waveOutOpen: audio_guest_pcm_open(%d,%d,%d) failed\n",
               rate, ch, bits);
    WRET(cpu, 6, (uint32_t)WO_MMSYSERR_NODRIVER);
    return;
  }
  audio_guest_pcm_set_done_callback(wo_block_done, NULL);
  W.open = 1;
  W.rate = rate;
  W.channels = ch;
  W.bits = bits;
  W.paused = 0;
  W.opens++;
  if (phwo) g_st32(cpu, phwo, WO_HANDLE);
  win32_logf("winmm: waveOutOpen(%d Hz, %d ch, %d bit, cb=%x flags=%x) -> %x\n",
             rate, ch, bits, callback, flags, WO_HANDLE);
  if ((callback & CALLBACK_TYPEMASK) == CALLBACK_FUNCTION)
    win32_logf("winmm: callback=%x is a guest function; this port reports "
               "completion through WHDR_DONE instead of invoking it\n",
               callback);
  WRET(cpu, 6, (uint32_t)WO_MMSYSERR_NOERROR);
}

void win_winmm_waveOutPrepareHeader(cpu_t *cpu) {
  WIN_BEGIN(cpu);
  uint32_t hwo = WA(cpu, 0);
  uint32_t hdr = WA(cpu, 1);
  uint32_t cb = WA(cpu, 2);

  if (!W.open || hwo != WO_HANDLE) WRET(cpu, 3, (uint32_t)WO_MMSYSERR_INVALHANDLE);
  else if (!hdr || !g_range(cpu, hdr, WHDR_SIZE) || cb < WHDR_SIZE) {
    WRET(cpu, 3, (uint32_t)WO_MMSYSERR_INVALPARAM);
  } else {
    uint32_t f = hdr_flags(cpu, hdr);
    f = (f | WHDR_PREPARED) & ~(WHDR_DONE | WHDR_INQUEUE);
    g_st32(cpu, hdr + WHDR_FLAGS, f);
    WRET(cpu, 3, (uint32_t)WO_MMSYSERR_NOERROR);
  }
}

void win_winmm_waveOutWrite(cpu_t *cpu) {
  WIN_BEGIN(cpu);
  uint32_t hwo = WA(cpu, 0);
  uint32_t hdr = WA(cpu, 1);
  uint32_t cb = WA(cpu, 2);
  uint32_t data, bytes, frames, frame_bytes;
  int accepted;

  if (!W.open || hwo != WO_HANDLE) {
    WRET(cpu, 3, (uint32_t)WO_MMSYSERR_INVALHANDLE);
    return;
  }
  if (!hdr || !g_range(cpu, hdr, WHDR_SIZE) || cb < WHDR_SIZE ||
      !(hdr_flags(cpu, hdr) & WHDR_PREPARED)) {
    WRET(cpu, 3, (uint32_t)WO_WAVERR_UNPREPARED);
    return;
  }
  data = g_ld32(cpu, hdr + WHDR_LPDATA);
  bytes = g_ld32(cpu, hdr + WHDR_BUFLEN);
  frame_bytes = (uint32_t)(W.channels * (W.bits / 8));
  frames = frame_bytes ? bytes / frame_bytes : 0;

  if (!data || !frames || !g_range(cpu, data, bytes)) {
    hdr_set_done(cpu, hdr);        /* nothing to play: complete it */
    W.writes++;
    WRET(cpu, 3, (uint32_t)WO_MMSYSERR_NOERROR);
    return;
  }
  {
    uint32_t f = hdr_flags(cpu, hdr);
    f = (f | WHDR_INQUEUE) & ~WHDR_DONE;
    g_st32(cpu, hdr + WHDR_FLAGS, f);
  }
  if (W.paused) {
    /* a paused device still accepts data; the mixer will not consume it */
  }
  /* the audio core works with *host* pointers: translate the guest buffer */
  accepted = audio_guest_pcm_queue(g_ptr(cpu, data), (int)frames,
                                   (void *)(uintptr_t)hdr);
  W.writes++;
  if (accepted <= 0) {
    hdr_set_done(cpu, hdr);
    W.frames_dropped += frames;
    win32_trace("winmm", "waveOutWrite", "dropped %u frames (ring full)\n",
                frames);
  } else {
    W.frames_queued += (uint32_t)accepted;
    if ((uint32_t)accepted < frames) {
      W.frames_dropped += frames - (uint32_t)accepted;
      win32_trace("winmm", "waveOutWrite", "partial: %d of %u frames\n",
                  accepted, frames);
    }
  }
  WRET(cpu, 3, (uint32_t)WO_MMSYSERR_NOERROR);
}

void win_winmm_waveOutUnprepareHeader(cpu_t *cpu) {
  WIN_BEGIN(cpu);
  uint32_t hwo = WA(cpu, 0);
  uint32_t hdr = WA(cpu, 1);
  uint32_t cb = WA(cpu, 2);

  if (!W.open || hwo != WO_HANDLE) {
    WRET(cpu, 3, (uint32_t)WO_MMSYSERR_INVALHANDLE);
  } else if (!hdr || !g_range(cpu, hdr, WHDR_SIZE) || cb < WHDR_SIZE) {
    WRET(cpu, 3, (uint32_t)WO_MMSYSERR_INVALPARAM);
  } else if (hdr_flags(cpu, hdr) & WHDR_INQUEUE) {
    WRET(cpu, 3, (uint32_t)WO_WAVERR_STILLPLAYING);
  } else {
    uint32_t f = hdr_flags(cpu, hdr) & ~WHDR_PREPARED;
    g_st32(cpu, hdr + WHDR_FLAGS, f);
    WRET(cpu, 3, (uint32_t)WO_MMSYSERR_NOERROR);
  }
}

void win_winmm_waveOutReset(cpu_t *cpu) {
  WIN_BEGIN(cpu);
  uint32_t hwo = WA(cpu, 0);
  if (!W.open || hwo != WO_HANDLE) {
    WRET(cpu, 1, (uint32_t)WO_MMSYSERR_INVALHANDLE);
    return;
  }
  /* every queued block is completed by the flush callbacks */
  audio_guest_pcm_flush();
  WRET(cpu, 1, (uint32_t)WO_MMSYSERR_NOERROR);
}

void win_winmm_waveOutClose(cpu_t *cpu) {
  WIN_BEGIN(cpu);
  uint32_t hwo = WA(cpu, 0);
  if (!W.open || hwo != WO_HANDLE) {
    WRET(cpu, 1, (uint32_t)WO_MMSYSERR_INVALHANDLE);
    return;
  }
  audio_guest_pcm_flush();
  audio_guest_pcm_set_done_callback(NULL, NULL);
  audio_guest_pcm_close();
  W.open = 0;
  win32_logf("winmm: waveOutClose (%u opens, %u writes, %u frames, %u drops, "
             "%u done events)\n", W.opens, W.writes, W.frames_queued,
             W.frames_dropped, W.done_events);
  WRET(cpu, 1, (uint32_t)WO_MMSYSERR_NOERROR);
}

void win_winmm_waveOutPause(cpu_t *cpu) {
  WIN_BEGIN(cpu);
  uint32_t hwo = WA(cpu, 0);
  if (!W.open || hwo != WO_HANDLE) {
    WRET(cpu, 1, (uint32_t)WO_MMSYSERR_INVALHANDLE);
    return;
  }
  W.paused = 1;
  audio_guest_pcm_pause(1);
  WRET(cpu, 1, (uint32_t)WO_MMSYSERR_NOERROR);
}

void win_winmm_waveOutRestart(cpu_t *cpu) {
  WIN_BEGIN(cpu);
  uint32_t hwo = WA(cpu, 0);
  if (!W.open || hwo != WO_HANDLE) {
    WRET(cpu, 1, (uint32_t)WO_MMSYSERR_INVALHANDLE);
    return;
  }
  W.paused = 0;
  audio_guest_pcm_pause(0);
  WRET(cpu, 1, (uint32_t)WO_MMSYSERR_NOERROR);
}

void win_winmm_waveOutSetVolume(cpu_t *cpu) {
  WIN_BEGIN(cpu);
  uint32_t hwo = WA(cpu, 0);
  uint32_t vol = WA(cpu, 1);
  if (!W.open || hwo != WO_HANDLE) {
    WRET(cpu, 2, (uint32_t)WO_MMSYSERR_INVALHANDLE);
    return;
  }
  W.volume = vol;
  /* the cheap winmm volume API is a 16-bit left/right pair; fold it into the
   * engine master volume so Bink playback honours it too */
  {
    float l = (float)(vol & 0xFFFFu) / 65535.0f;
    float r = (float)((vol >> 16) & 0xFFFFu) / 65535.0f;
    float v = (l + r) * 0.5f;
    if (vol != 0xFFFFFFFFu) audio_set_master_volume(v);
  }
  WRET(cpu, 2, (uint32_t)WO_MMSYSERR_NOERROR);
}

void win_winmm_waveOutGetNumDevs(cpu_t *cpu) {
  WIN_BEGIN(cpu);
  WRET(cpu, 0, 1u);
}

/* WAVEOUTCAPSA: wMid, wPid, vDriverVersion, szPname[32], dwFormats,
 * wChannels, wReserved1, dwSupport -- 52 bytes. */
void win_winmm_waveOutGetDevCapsA(cpu_t *cpu) {
  WIN_BEGIN(cpu);
  uint32_t id = WA(cpu, 0);
  uint32_t caps = WA(cpu, 1);
  uint32_t cb = WA(cpu, 2);
  static const char name[] = "Enclave AAudio output";
  uint32_t i;

  if (!caps || cb < 52 || !g_range(cpu, caps, 52)) {
    WRET(cpu, 3, (uint32_t)WO_MMSYSERR_INVALPARAM);
    return;
  }
  memset(cpu->mem + caps, 0, 52);
  if (id != WAVE_MAPPER && id != 0) {
    WRET(cpu, 3, (uint32_t)WO_MMSYSERR_BADDEVICEID);
    return;
  }
  g_st16(cpu, caps + 0, 1);          /* wMid: Microsoft              */
  g_st16(cpu, caps + 2, 1);          /* wPid                         */
  g_st32(cpu, caps + 4, 0x0100);     /* vDriverVersion                */
  for (i = 0; i + 1 < 32 && name[i]; i++) cpu->mem[caps + 8 + i] = (uint8_t)name[i];
  cpu->mem[caps + 8 + i] = 0;
  g_st32(cpu, caps + 40, 0x00000004); /* WAVE_FORMAT_2M08 | 2M16 ... */
  g_st16(cpu, caps + 44, 2);          /* wChannels                    */
  g_st32(cpu, caps + 48, 0x0001);     /* dwSupport: volume control     */
  WRET(cpu, 3, (uint32_t)WO_MMSYSERR_NOERROR);
}

/* ---------------------------------------------------------------------- */
/* time                                                                   */
/* ---------------------------------------------------------------------- */
void win_winmm_timeGetTime(cpu_t *cpu) {
  WIN_BEGIN(cpu);
  /* The engine (and binkw32) start calling timeGetTime long before
   * CSoundSystem creates its DirectSound buffers.  It is the earliest audio
   * API this port implements that the guest touches, so it is also the
   * natural place to install the DirectSound playback backend: no buffer can
   * then be created before the bridge is listening.  Idempotent and a single
   * flag test per call. */
  audio_dsbridge_install();
  WRET(cpu, 0, wo_now_ms());
}

void win_winmm_timeBeginPeriod(cpu_t *cpu) {
  WIN_BEGIN(cpu);
  WRET(cpu, 1, 0u);      /* TIMERR_NOERROR */
}

void win_winmm_timeEndPeriod(cpu_t *cpu) {
  WIN_BEGIN(cpu);
  WRET(cpu, 1, 0u);
}

/* ---------------------------------------------------------------------- */
/* MCI (CD audio in the original build; there is no CD in the port)        */
/* ---------------------------------------------------------------------- */
void win_winmm_mciSendStringA(cpu_t *cpu) {
  WIN_BEGIN(cpu);
  uint32_t cmd = WA(cpu, 0);
  uint32_t ret = WA(cpu, 1);
  uint32_t retlen = WA(cpu, 2);
  uint32_t hwnd = WA(cpu, 3);
  char text[128];
  (void)hwnd;
  /* MSystem.dll calls MCI while CSoundSystem initialises (CD audio in the
   * 2002 build), i.e. right around the DirectSound setup */
  audio_dsbridge_install();
  text[0] = 0;
  if (cmd) g_strcpy_out(cpu, cmd, text, sizeof text);
  win32_trace("winmm", "mciSendStringA", "\"%s\"\n", text);
  if (ret && retlen)
    g_strcpy_in(cpu, (char *)(uintptr_t)ret, retlen, "");
  WRET(cpu, 4, 0u);
}
